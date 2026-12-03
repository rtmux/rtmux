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

/* New message passing code. Faster version than original -- optimizes for the
 * common I/O service cases:
 * - process to process msgpass
 * - small messages (less than 128-256 bytes) or...
 * - larger messages with multi-iov_t
 * - normally, offsets into copy routine are zero
 * - msginfo is requested
 * - we rarely get send-blocked
 * - send and reply length are requested
 *
 * It improves performance by doing the following For short messaged:
 * - dramatically increases the range of messages handled through the
 *   short message path (from 32 up to about 256 bytes)
 * - allows the handling of multi-iov_t short messages
 * - the 2 changes above typically allow handling of 95%+ of send and
 *   80%+ of replies in the fast path (it was less than 50% with old code)
 * Large messages are improved as follows:
 * - make a copy of the incoming IOVs before blocking (up to a max)
 * - the fast copy routine now integrates the as map and copy in one
 * - we branch off early after checking that we meet conditions above
 *
 * We also remove the specret processing if possible. This leads to some
 * simplifications, and also solves some of the issues with the non-atomicity of
 * the message xfer code in the kernel (a reply to a thread sneaking in between
 * the receive and specret path, for example)
 */

/* memcpy routines inlined — arch-specific override via runtime.h */

#ifndef __inline_xfer_memcpy
#define __inline_xfer_memcpy(a, b, c) memcpy(a, b, c)
#endif

#ifndef NO_INLINE_BLOCKANDREADY
#if CONFIG_PROCESSORS_MAX <= 1
#define INLINE_BLOCKANDREADY
#endif
#endif

/* Fast path rcvinfo stuffing for the local case with no pending unblock */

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

        /* The OPTIONAL bit lives in the native-transfer flags but must not
         * reach rtmux_cap_transfer_to, which requires a zero flags field.
         */
        xfers[i].flags =
            hdr->xfers[i].flags & ~(uint32_t) _IO_NATIVE_CAP_XFER_OPTIONAL;
        if ((hdr->xfers[i].flags & _IO_NATIVE_CAP_XFER_OPTIONAL) == 0)
            all_optional = false;
    }
    ret = rtmux_cap_transfer_to_ctx(&sender->process->endpoint_caps,
                                    &receiver->process->endpoint_caps, xfers,
                                    out, hdr->nxfers, objects, contexts);
    if (ret != EOK) {
        /* An all-optional transfer that will not fit in the receiver's table is
         * dropped, not fatal: the reply is delivered with no caps installed
         * (nxfers cleared) rather than failing. Any required transfer still
         * fails the reply.
         */
        if (ret == ENOSPC && all_optional) {
            hdr->nxfers = 0;
            return EOK;
        }
        return ret;
    }

    /* A gating cap that reached another process makes it a holder of the
     * channel, so the channel's destroy revokes it there. The transfer read
     * each cap's context under the table locks it held; any other cap costs one
     * compare here.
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

/* Read up to want bytes from the head of the active sender's own message into a
 * kernel buffer.
 *
 * Returns EOK with the bytes read in *copied, XFER_SRC_FAULT, or E2BIG when the
 * bytes are not within the first NATIVE_HDR_ENTRIES_MAX entries.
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

/* Move a few bytes between the head of a message and a kernel buffer through
 * xfermsg_peek, with one side's vector swapped for the buffer: the receiver's
 * to read the head of the sender's message (to_receiver false), the sender's to
 * write over the head of the receiver's buffers. The copy proper is over by
 * now, but its restart links and byte count are the transfer's result, so they
 * are saved around the borrowed transfer and put back.
 *
 * Returns 0 with the bytes moved in *moved, XFER_SRC_FAULT, XFER_DST_FAULT, or
 * XFER_YIELD when the user side's vector is too sparse (see
 * NATIVE_HDR_ENTRIES_MAX).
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

/* Write len bytes over the head of the active receiver's own buffers, whose
 * address space is current.
 *
 * Returns 0, XFER_DST_FAULT, or XFER_YIELD when the bytes do not fit within the
 * first NATIVE_HDR_ENTRIES_MAX entries of its vector.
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

/* What fastmsg_native_cap_finish_long() found wrong: a fault on one side
 * (XFER_SRC_FAULT, XFER_DST_FAULT), or an errno for a message that is refused
 * with nothing at fault (a bad header, a capability that cannot be transferred,
 * a header spread too wide in the sender's vector).
 *
 * With XFER_DST_FAULT, rcv_err is the receiver's errno: EFAULT for memory it
 * cannot be written through, EINVAL for a vector whose head lies behind more
 * entries than the kernel walks. That one names no bad address, so it is the
 * error a sender gets for the same shape and not the one that sends its owner
 * looking for a wild pointer.
 */
struct native_cap_status {
    int fault;
    int err;
    int rcv_err;
};

/* The last step of a long message's delivery, once its bytes are in the
 * receiver's buffers and nothing can restart the call any more: look at the
 * head of the message for a native capability header and install the
 * capabilities it names.
 *
 * The head is read once more from the sender, into a kernel snapshot, and it is
 * the snapshot that is parsed, has the installed ids put into it, and is then
 * written over the head of what the receiver was given. So the header the
 * receiver sees is the one the kernel examined, whatever a sibling of the
 * sender did to the original between the copy and now: no rewrite of nxfers or
 * of an id can reach the receiver as if the kernel had installed it. It comes
 * after the copy so that the copy can restart at will (an install ahead of it
 * would be repeated), and after the last point at which the call can be
 * abandoned, so that nothing is installed for a message that is not delivered.
 *
 * tx records what was installed, for fastmsg_native_cap_rollback() if the
 * delivery still fails.
 *
 * rcv_local: the active thread is neither side (the msg copier) and keeps the
 * receiver's own address space current, so the head is written back there
 * directly, as the receiver itself does it. A write-back through the transfer
 * machinery would map the kernel snapshot as the sender's source, which the
 * sender's boundary refuses.
 *
 * Returns true when all is well.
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

    /* What the copy delivered: the receiver has no more of the head. */
    uint32_t delivered = sender->args.ms.msglen;

    tx->hdr = NULL;
    tx->nxfers = 0;
    st->fault = st->err = 0;
    st->rcv_err = EFAULT;

    /* The first bytes say whether this is a native message at all; only one
     * that is has a header worth reading whole. Any other message is held to no
     * more than that its first few bytes are near the front.
     */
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

        /* The receiver holds `delivered` bytes of the message as it was when it
         * was copied. A head that is shorter now than what was delivered of it
         * cannot be vouched for: the sender's vector was cut down since, and
         * what the receiver holds past the cut was never looked at.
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
            /* The receiver was given less than the header: nothing is installed
             * for it, and the part it holds must not name ids.
             */
            hdr.nxfers = 0;
        } else {
            /* Only a receiver that was given the whole header gets what it
             * names: one with a shorter buffer could not find the ids.
             */
            ret = fastmsg_native_cap_install_buffer(
                sender, receiver, (uint8_t *) &hdr, sizeof(hdr), reply, tx);
            if (ret != EOK) {
                st->err = ret;
                return false;
            }
            tx->hdr = NULL; /* the snapshot is not rolled back, the table is */
        }
    }

    /* The receiver's own address space is current when it is the active thread;
     * otherwise the write goes through the transfer machinery.
     */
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

/* send_queue mixes thread senders with queued notifications, and only a thread
 * has internal_flags. A notification overlays that field with its value/id, so
 * testing RTMUX_ITF_MSG_DELIVERY on one reads payload bits: a disconnect notice
 * whose scoid was odd looked "claimed" and was skipped by every receive, then
 * sat in the queue holding its soul forever. Only thread entries can be
 * claimed.
 */
static inline int send_entry_claimed(const thread_t *thp)
{
    unsigned t = TYPE_MASK(thp->type);

    return t != TYPE_NOTIFICATION && t != TYPE_VNOTIFICATION &&
           (thp->internal_flags & RTMUX_ITF_MSG_DELIVERY);
}

/* Called with chp->lock held. Notifications share the queue with senders, but a
 * notification-only receiver must not retry for an ordinary message.
 */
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
/* internal_flags is written from several harts (see ITF_SET in macros.h): the
 * peer's word may take a concurrent WAIT_PENDING / MSG_FORCE_RDY update from
 * another hart while a transfer runs, so every update here is an atomic RMW. A
 * plain |= or &= ~ reads the word, then writes it back, discarding that update
 * (a lost MSG_FORCE_RDY leaves the aborted thread waiting forever).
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

/* The copy of a message between a thread and its peer, for send, receive and
 * reply: a step per kernel entry (xfermsg_bounded), XFER_RESTART when the step
 * is over. A native capability header in it is dealt with afterwards
 * (fastmsg_native_cap_finish_long), so the copy itself can always restart.
 */
static inline int fastmsg_xfer(thread_t *dthp, thread_t *sthp)
{
    return xfermsg_bounded(dthp, sthp, 0, 0);
}

/* End the wait of thp, a queued sender or a parked receiver that the caller has
 * claimed, with err (force_ready_claimed), holding no other claim beside.
 *
 * A send holds a link on its connection, which the wake drops: when it is the
 * last one (a sibling closed the fd meanwhile), the detach frees the connection
 * after a grace period, waited for in place. This hart counts as quiescent
 * while it waits, so the read section that keeps the caller's channel allocated
 * does not hold across this call: the caller either has the channel pinned
 * (channel_match_pin_locked) or does not use it afterwards. And as a destroy
 * drain may be waiting for a claim of the caller's while this hart waits for
 * that drain's hart, the caller holds none.
 */
static void fastmsg_end_claimed(thread_t *thp, unsigned err)
{
    (void) force_ready_claimed(thp, err);
}

/* A receive ended the wait of the sender it claimed (a refused send, a source
 * fault, a deferred wake) and means to look at the queue again: it restarts, to
 * look the channel up afresh, since the wake may have waited out the grace
 * period that kept chp allocated (fastmsg_end_claimed).
 */
static int fastmsg_receive_again(thread_t *act)
{
    KCALL_RESTART(act);
    act->restart = NULL;
    return ENOERROR;
}

/* Matching a queued send with a parked receiver, without either of them.
 *
 * A send that finds every parked receiver claimed by other senders queues
 * itself, and a receive that finds every queued send claimed by other receivers
 * parks. Either is right only while the claim it stepped around goes on to a
 * delivery. A claim can end without one (an immediate timeout, a signal or
 * cancel restart, a refused capability transfer, a fault on one side, a step
 * that yields), and the endpoint it held is then eligible again with a partner
 * already waiting for it on the other queue, and nobody left to bring the two
 * together: both stay blocked for good. Waking one of them to look again (a
 * restart of its kernel call from another thread) cannot be made right: its
 * arguments, its timeout, its signal state all belong to its own entry.
 *
 * So the pair is completed here, by whichever thread ended the claim or
 * published an endpoint, while both stay blocked. Under chp->lock the first
 * eligible receiver and the first eligible entry of the send queue are claimed
 * (MSG_DELIVERY) without changing either blocked_on, so a timeout, a signal or
 * a teardown of either is deferred to this thread (MSG_FORCE_RDY) and the
 * channel destroy drain waits for the claims as it does for any other. The
 * transfer runs with both blocked, and the receiver is readied only with a
 * final result: a message, or the error that ended its wait.
 *
 * The matcher runs on a one-hart kernel too, where remote_ipc_msg relies on it.
 * There force_ready does not defer to claims (CONFIG_SMP_MSGOPT), and the copy
 * and commit rely on the kernel call not being preempted, as the send path's
 * own copy to a waiting receiver does there.
 *
 * A send buffered in its sender (BUFF_MSG, at most the short-message buffer) is
 * copied here, by the matching thread. A long one (or a short one spread over
 * more than the buffered path takes) needs a stepped copy that can outlast this
 * kernel entry: the pair is claimed here and handed, as a job, to the msg
 * copier (msg_copy_* below), which copies it a bounded step per kernel call and
 * completes it as this thread would. Any other entry of the send queue is
 * passed over.
 */

/* Long sends are matched only where claims are honoured across kernel entries
 * (see the msg copier below).
 */
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
#define MSG_COPY_JOBS
#endif

/* The classes of free receiver match_pick_locked scans for: bit (longs << 2 |
 * sends << 1 | info), and longs implies sends, so 0-3 and 6-7.
 */
#ifdef MSG_COPY_JOBS
#define MATCH_CLASSES_ALL 0xcfU
#else
#define MATCH_CLASSES_ALL 0x0fU /* longs is never set */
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

/* Under chp->lock: what can be done with snd, an unclaimed thread entry of the
 * send queue. One still queueing itself (WAIT_PENDING) matches when it is done;
 * one without a connection is in no state to deliver and is left alone, as the
 * receive path leaves it.
 */
static enum match_kind match_sender_kind_locked(const thread_t *snd)
{
    /* The acquire orders the reads of the sender's state, blocked_on and saved
     * arguments after its WAIT_PENDING clear, which follows their stores.
     */
    if (__atomic_load_n(&snd->internal_flags, __ATOMIC_ACQUIRE) &
        (RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_WAIT_PENDING))
        return MATCH_STOP;

    /* A thread's local send (STATE_SEND), or the remote IPC thread's send of a
     * buffered message to a local channel (STATE_NET_SEND, remote_ipc_msg),
     * which the receive path takes alike. A virtual thread's is not taken here:
     * nothing creates one (ksys_msg_sendv), and its soul has no wake count and
     * no lifetime the match could hold it by.
     */
    if (TYPE_MASK(snd->type) != TYPE_THREAD ||
        (snd->state != STATE_SEND && snd->state != STATE_NET_SEND) ||
        !snd->blocked_on)
        return MATCH_STOP;

    /* A send on a network connection waits for its reply on the remote IPC
     * channel's reply queue, not on this one's (force_ready takes the queue
     * from remote_ipc for it): the receive path keeps that arrangement.
     */
    if (((const connect_t *) snd->blocked_on)->flags & COF_NETCON)
        return MATCH_STOP;
    if (IMTO(snd, STATE_REPLY))
        return MATCH_BOUNCE;
    if (!(snd->flags & RTMUX_FLG_THR_BUFF_MSG))
        return msg_copy_takes_send_locked(snd) ? MATCH_LONG : MATCH_STOP;
    return MATCH_BUFFERED;
}

/* Under chp->lock: choose the pair to complete, if any. The receivers are those
 * on the receive queue that are parked and free: one still parking
 * (WAIT_PENDING) matches when it is done, and one claimed is someone else's.
 * For each, in queue order, the entry is the first of the send queue, in its
 * order, that the receiver accepts and the matcher can complete now or hand to
 * the copier: an entry it cannot (a long send from a thread in a borrowed
 * address space, say) is passed over rather than allowed to hide the
 * deliverable ones queued behind it, which would stay stranded beside the
 * parked receiver after it leaves.
 */
static enum match_kind match_pick_locked(channel_t *chp,
                                         thread_t **rcvp,
                                         thread_t **sndp)
{
    unsigned tried = 0; /* receiver classes whose scan found nothing */
    thread_t *rcv, *snd;

    /* Nothing to pair: return before walking either queue, so a pass with no
     * work costs no interrupts-off time beyond the lock.
     */
    if (chp->destroying || !chp->receive_queue || !pril_first(&chp->send_queue))
        return MATCH_STOP;
    for (rcv = chp->receive_queue; rcv; rcv = rcv->next.thread) {
        /* Acquire, as for the sender: a receiver seen with WAIT_PENDING clear
         * is seen with the state, blocked_on and args.ri it stored before.
         */
        unsigned f = __atomic_load_n(&rcv->internal_flags, __ATOMIC_ACQUIRE);
        bool sends, info, longs;
        unsigned cls;

        if (f & (RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_WAIT_PENDING))
            continue;
        if (rcv->state != STATE_RECEIVE || rcv->blocked_on != chp)
            continue;
        sends = !(f & RTMUX_ITF_RCVNOTIFICATION);
        info = rcv->args.ri.info != NULL;
        longs = sends && msg_copy_takes_receiver_locked(rcv);
        cls = 1U << ((longs ? 4 : 0) | (sends ? 2 : 0) | (info ? 1 : 0));

        /* What a receiver accepts depends only on whether it takes sends,
         * whether it asked for msg_info, and whether the copier can write a
         * long send into it: the send queue is scanned once for each such class
         * of free receiver, the first of the class in queue order.
         */
        if (tried & cls)
            continue;

        /* A receiver the copier can write into accepts all that the same
         * receiver without it would, and long sends besides: its scan covers
         * that class too, so a channel with no borrowed address space reaches
         * every class from the four its receivers have.
         */
        tried |= cls | (longs ? cls >> 4 : 0);

        /* Every later receiver is of a class already scanned: once all six that
         * exist are, the walk ends here, so a pass is one receive-queue walk
         * and at most six send-queue walks.
         */
        for (snd = pril_first(&chp->send_queue); snd; snd = snd->next.thread) {
            unsigned type = TYPE_MASK(snd->type);
            enum match_kind kind;

            /* A notification overlays internal_flags with its payload: test its
             * type before anything else (send_entry_claimed).
             */
            if (type == TYPE_NOTIFICATION) {
                kind = MATCH_NOTIFY;
            } else if (type == TYPE_VNOTIFICATION) {
                /* A remote send's notification names its sending thread, whose
                 * msg_info a receive that asked for one is given: read from
                 * that thread while it waits on another channel, with nothing
                 * here to tell its wait from a later one, and under the reading
                 * hart's own credentials. Only a receive without info takes it
                 * from here; the receive path takes the others.
                 */
                if (info)
                    continue;
                kind = MATCH_NOTIFY;
            } else if (!sends) {
                continue;
            } else {
                kind = match_sender_kind_locked(snd);
            }

            /* The copier writes a long send into the receiver's own address
             * space only (msg_copy_takes_receiver_locked): a receiver that runs
             * in a borrowed one leaves it to the next receive.
             */
            if (kind == MATCH_LONG && !longs)
                continue;
            if (kind != MATCH_STOP) {
                *rcvp = rcv;
                *sndp = snd;
                return kind;
            }
        }
        if (tried == MATCH_CLASSES_ALL)
            break;
    }
    return MATCH_STOP;
}

/* Hand the queued notification pup to rcv, a free parked receiver, picked with
 * it in the caller's window of chp->lock, and ready rcv. The occurrence is
 * taken off the queue in that window, so it is this receive's whatever happens
 * next, as the receive path takes it; its bytes are copied by rcv itself, at
 * its special return (RTMUX_FLG_THR_NOTIFICATION), as notification_deliver does
 * for a receiver in another address space, and a fault there is the receive's
 * own EFAULT.
 *
 * No claim is needed: rcv leaves the queue with no channel named
 * (RECEIVER_TAKEN) in the window that chose it, so a force_ready either took it
 * off before or now leaves it to us. Entered with chp->lock held, which it
 * drops.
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
    notification_remove(chp, pup); /* may free pup */
    thread_set_pend_loan(rcv, channel_pending_loan_locked(chp));

    LINKPRIL_REM(rcv);
    RECEIVER_TAKEN(rcv);
    ITF_CLR(rcv, RTMUX_ITF_RCVNOTIFICATION);
    rcv->restart = NULL;
    rcv->args.ri.code = (int8_t) code;
    rcv->args.ri.value = value;
    rcv->args.ri.id = id;
    atomic_or(&rcv->flags, RTMUX_FLG_THR_NOTIFICATION);
    SETKSTATUS(rcv, 0);
    msg_notification_received(rcv, code, (int) value, gen);
    kspinlock_unlock(&chp->lock);

    /* The loan and partition the receive path gives a notification's receiver
     * (notification_lend), for a thread that is on no queue until ready()
     * below.
     */
    notification_lend(rcv, chp, prio);
    thread_prio_settle(rcv);
    ready(rcv);
}

/* Give up the claim on thp, which stays queued for another partner. A wake
 * deferred to the claim meanwhile ends its wait instead, and the claim goes in
 * the window that unlinks it (force_ready_claimed), so no rematch can serve it
 * first. Entered and left with chp->lock held, which the caller has pinned
 * (fastmsg_end_claimed); the caller holds no claim but thp's.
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

/* Complete the exchange of snd, blocked on cop, with rcv, both claimed by the
 * caller and still queued on chp, once the message is in the receiver's buffers
 * and anything it names installed: rcv readied with the rcvid, snd moved to the
 * reply queue. Nothing in it can fail, and it takes no wake deferred to rcv's
 * claim over the delivery. Entered with chp->lock held, which it drops; the
 * caller has chp pinned and holds no other claim.
 */
static void match_commit_locked(channel_t *chp,
                                thread_t *rcv,
                                thread_t *snd,
                                connect_t *cop)
{
    bool deferred;
    unsigned deferred_status = 0;
    uint32_t deferred_seq = 0;

    /* The exchange in one window, as the receive path makes it: the sender from
     * the send queue to the reply queue, the receiver off its queue with no
     * channel named (RECEIVER_TAKEN, so a force_ready from now on leaves it to
     * us), the rcvid as the receive's status, the request identity, the client
     * links and the loans.
     */
    pril_rem(&chp->send_queue, snd);
    if (snd->state == STATE_SEND) {
        snd->state = STATE_REPLY;
        snap_time(&snd->timestamp_last_block, 0);
        _TRACE_TH_EMIT_STATE(snd, REPLY);
        SETKSTATUS(rcv, (snd->tid << 16) | cop->scoid);
        msg_request_received(rcv, snd, cop);
    } else {
        /* The remote IPC thread's send: a NET_REPLY client and a negative
         * rcvid, as the receive path gives it.
         */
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

    /* The loan is made while the sender is still claimed, so a wake ending its
     * reply wait (which ends the loan through thread_client_departed) comes
     * after it. By default the receiver runs with message driven priority.
     */
    if ((chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) == 0) {
        unsigned notify_prio = msg_client_notify_prio(snd);

        thread_lend_msg(rcv, notify_prio ? notify_prio : snd->priority, true);
        rcv->dpp = snd->dpp;
        CRITICAL_INHERIT(rcv, snd);
    } else {
        thread_lend_msg(rcv, 0, false);
    }

    /* The delivery completes the receive, so it supersedes a wake deferred to
     * the receiver's claim since the last check, as in the send path's
     * receiver-found commit; the rcvid stored above is its status.
     */
    ITF_CLR(rcv, RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_MSG_FORCE_RDY);

    /* Arm the sender's reply timeout while it is still claimed, as the receive
     * path does and for the same reason, and take over a wake deferred to the
     * claim meanwhile: it now ends the reply wait.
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

/* Copy the buffered send of snd, blocked on cop, to rcv, both claimed by the
 * caller, and complete the exchange: rcv readied with the rcvid, snd moved to
 * the reply queue. A refused capability transfer ends the send with its error,
 * a fault on the receiver's side ends the receive with EFAULT, and a wake
 * deferred to either claim before the copy ends that wait; the other one stays
 * queued, and the caller's next pass matches it again.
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

    /* The message is parsed, and has the installed ids written into it, in a
     * copy: a match that is given up leaves the sender queued with its buffer
     * as it sent it. (An all-optional transfer that does not fit clears nxfers
     * in place, which no rollback undoes, and the next receiver might have had
     * room.)
     */
    if (msglen > sizeof(msg))
        msglen = sizeof(msg);
    memcpy(msg, snd->args.msbuff.buff, msglen);

    /* A long send that yielded part way into this receiver left its restart
     * link here, and a cursor that would resume past the bytes about to be
     * overwritten if this match is given up and that send comes back: cut the
     * link, so it starts over.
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

    /* The last point at which the match can be given up without a trace: a wake
     * deferred to either claim so far wins (it is about the wait as it stands),
     * and a destroy in progress gets both endpoints back on their queues for
     * its drain. Once the receiver's memory holds the message, the ids
     * installed for it are visible to its siblings, which can pin them, and a
     * rollback could no longer take them back: from then on the exchange
     * commits, as the receive and send paths commit once they have copied, and
     * a wake deferred meanwhile is dealt with as theirs are.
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

    /* The receiver's buffers and its info are in its own address space, made
     * current for the copy; the caller's is put back afterwards, as the kernel
     * call that brought us here goes on in it.
     */
    if (pc->pc_as_prp != rcv_as)
        vm_ops->as(rcv_as, &pc->pc_as_prp);

    /* The info goes first: it names no capability, so a fault on it is given up
     * with nothing visible to the receiver's siblings. msglen is clamped to
     * what the receive had room for, which it saved in args.ms.srcmsglen before
     * it parked (args.ri does not reach it).
     */
    if (rcv->args.ri.info) {
        fastmsg_fill_rcvinfo(rcv, snd, cop, &rep);
        if (rep.msglen > rcv->args.ms.srcmsglen)
            rep.msglen = rcv->args.ms.srcmsglen;

        /* The length a copy into the vector as it was measured would give;
         * anything else in rep.msglen was set on purpose (get_rcvinfo_for gives
         * the network manager 0) and is not corrected below.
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

        /* A step of entries at a time, as fastmsg_write_own_head walks, to know
         * how many bytes the vector took; the vector was checked when the
         * receive parked (at most XFER_IOV_LIMIT entries, inside its boundary),
         * and the walk is the one the receive path makes itself.
         */
        do {
            st = xfer_cpy_diov_step(rcv, rcv->args.ri.rmsg, rcv->args.ri.rparts,
                                    msg, msglen, &idx, &placed);
        } while (st == XFER_YIELD);

        /* A sibling may have changed the vector since the receive measured it:
         * the info says what was placed (unless its length was set on purpose,
         * above). The message is delivered by now, so a fault on this second
         * write is the receiver's own doing and does not undo it.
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

    /* The translated ids replace what the sender sent, for the server's later
     * reads of the buffer.
     */
    kspinlock_lock(&chp->lock);
    memcpy(snd->args.msbuff.buff, msg, msglen);
    match_commit_locked(chp, rcv, snd, cop);
}

/* Match queued sends with parked receivers on chp until no pair is left that
 * can be completed now. Each pass either delivers a send, which takes a
 * receiver off its queue, or ends one of the two waits, so the loop ends; it
 * goes on past a refused or bounced send so that one cannot strand a
 * deliverable send queued behind it. Entered with chp->lock held, which it
 * drops.
 *
 * The caller is in a kernel call with chp kept allocated (its connobj_rcu
 * section); the claimed threads are kept allocated by a tthread_rcu section,
 * and cannot leave their waits while claimed.
 */
static void msg_channel_match_locked(channel_t *chp)
{
    /* A pass can wait out a grace period (fastmsg_end_claimed, the deferred
     * sender wake), which ends the protection the caller's read section gives
     * chp: pin it, unless a destroy is under way, which leaves nothing to match
     * anyway.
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

/* Give up a send or receive claim on peer, still queued on chp, without a
 * delivery, and match what that left eligible. A wake deferred to the claim
 * ends peer's wait first (match_release_locked), so peer is not matched over
 * it. The caller holds no other claim, and does not use chp afterwards.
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

    /* A destroy is under way: its drain takes peer, and nothing is matched. The
     * deferred wake is still owed, with chp no longer locked after it.
     */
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
 * The matcher above completes a buffered send in place, but a long one (beyond
 * the short buffer, or spread over more iov entries than it takes) needs a
 * stepped copy, and a copy that outlasts the matching thread's kernel entry
 * cannot run in it: the stepped transfer keeps its cursor in the active thread
 * and resumes by restarting that thread's kernel call, which is the matching
 * thread's own call (a send, a receive, a timed-out send) and not a copy. So
 * the pair is claimed (MSG_DELIVERY on both, blocked_on unchanged, both still
 * queued) and handed to the msg copier, a roottask thread that does nothing but
 * call kext_msg_copy in a loop (servers/roottask/sys/main.c). Each call is one
 * step: the stepped copy of the most urgent job with the copier as the active
 * thread, so fastmsg_xfer is used as the receive path uses it and its
 * KCALL_RESTART is the copier's own preemption point; or, in the call whose
 * step ends the copy, the end of the job, completed as the matcher completes a
 * buffered send. Between steps a job's cursor is kept in the job, so the copier
 * can take a more urgent one at any step boundary. A job is in the copier's
 * hands (RUNNING) only inside one of its calls; between calls it is QUEUED,
 * where a destroy can take it.
 *
 * Why a thread of its own, and why that one. Making the parked receiver run the
 * copy (at its special return) would end its receive wait before there is a
 * result, and a source fault or a refused capability would then have to put it
 * back on the queue with its timeout and signal state rebuilt. Copying in the
 * thread that ended the claim would have an unrelated, often low-priority,
 * thread do an unbounded copy that dies with it. A thread of the kernel process
 * cannot make a kernel call (syscall_priv is a plain call in the kernel, an
 * S-mode ecall goes to SBI) and would run its kernel work on its own stack,
 * which another hart can resume it on while the first still leaves the kernel
 * on it. A roottask thread is an ordinary user thread: its kernel calls enter
 * and leave through thp->reg on the per-CPU kernel stack, and block, restart
 * and migrate as every user thread's do. One copier is enough for a fallback
 * path; concurrent long matched copies are taken in priority order.
 *
 * Lifetime. A claimed thread cannot leave its wait: force_ready defers to the
 * claim (MSG_FORCE_RDY), process exit asks roottask to retry while a thread is
 * claimed, and the channel drains wait for claims. So the two claims are the
 * job's references to its threads, and the job's record lives in its receiver
 * (thread_t.copy_job), which needs no allocation. The record is taken off every
 * list under msg_copy_slock before either claim is given up, and the receiver
 * is always given up first: its wake drops no connection link and so never
 * waits for a grace period, while the sender's can (fastmsg_end_claimed), and
 * by then the copier holds no claim that a destroy's drain could be spinning
 * on. The channel is pinned once per job (match_pins), the sender's connection
 * is held by its own send link until the commit moves it to its reply wait, and
 * both address spaces are each endpoint's own (as_prp == process), which cannot
 * go while the claimed thread lives.
 *
 * Wakes. A wake deferred to either claim (a timeout, a signal, a cancel, a
 * teardown) wins up to the commit: the job is given up and that wait ends with
 * the deferred status. The receiver's timer is left running until then. The
 * deferral moves the job ahead of its bucket's payload work
 * (msg_copy_wake_deferred), so the wake waits for the copier's current step,
 * the give-up of urgent jobs ahead of it (each the claim release tail any
 * claimer runs: a rematch of its channel, and for a sender ended with the wake
 * possibly a grace period) and the steps of more urgent jobs, never for a copy
 * no more urgent than its own. A destroy of the channel stores ->destroying,
 * then gives up a queued job as its drain meets the job's claim
 * (msg_copy_cancel_claimed); a running one gives itself up at the end of its
 * step, and a job published after the store gives itself up at once.
 *
 * Priority. A job runs at max(receiver, sender), followed as either changes
 * (msg_copy_prio_changed, from prio_apply), and the copier, whose own priority
 * is 1, is lent the most urgent of its jobs (pend_loan), so a copy is neither
 * held up by unrelated lower work nor holds up higher work beyond one step.
 *
 * Only an SMP kernel defers to claims (CONFIG_SMP_MSGOPT). A one-hart build
 * cannot strand a send this way at all: its kernel calls are not preempted, so
 * no claim outlives the kernel entry that took it and nothing can queue behind
 * one. There the copier is never registered and long sends are passed over.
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
 * job record is written before it is published by the matcher that claimed its
 * endpoints (under the channel lock), and its cursor between steps only by the
 * copier call that holds the job running. It is a leaf (LOCK_CLASS_MSG_COPY):
 * nothing is taken while it is held but, with CONFIG_DEBUG_INJECT, the copier
 * hold fixture's debug lock (inject_copier_hold_begin,
 * inject_copier_cancelled). It is taken with no lock held, under a channel lock
 * where a wake is deferred to a claim (msg_copy_wake_deferred), and possibly
 * under a sync chain lock from prio_apply (msg_copy_prio_changed); a destroy
 * flag read under it is read with an acquire load.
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
 * reads a source from or writes a receiver into (the receiver's is made current
 * for each step): a thread in another process's (a bound roottask thread) is
 * left to the receive path. A borrow cannot begin on a blocked thread, but its
 * end clears as_prp, so a job checks again at every step.
 */
#ifdef MSG_COPY_JOBS
static bool msg_copy_own_space(const thread_t *thp)
{
    return __atomic_load_n(&thp->as_prp, __ATOMIC_ACQUIRE) == thp->process;
}
#endif

/* Under chp->lock: whether the copier can take snd's send, an unbuffered local
 * send.
 */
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

/* Under chp->lock: whether the copier can write a long send into rcv, a free
 * parked receiver.
 */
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

/* Under chp->lock, with rcv and snd just claimed by the matcher: fill in the
 * job, which takes its own pin on chp (the pick found it not destroying under
 * this lock). A long send that yielded part way into rcv left its restart link
 * here, with a cursor in that sender's call: cut it, so the job starts over.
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
/* The job's priority: its receiver's or its sender's, whichever is higher. Each
 * is stored before prio_apply reports a change, so a reader under
 * msg_copy_slock that misses a change is followed by its report.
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

/* Queue rcv's job in its bucket: FIFO, an urgent job (one a wake waits on)
 * after the urgent ones already there and ahead of the rest, so it is served
 * before any payload step of a job no more urgent than it. Each bucket keeps a
 * pointer to its tail and to the link after its urgent jobs, both the head when
 * it is empty.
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

/* Lend the copier the most urgent of its jobs: the running one or the highest
 * queued one, none when it has none. Compared with the loan word itself, so a
 * loan some other path reset is put back by the next recomputation.
 *
 * Returns whether the word changed, for the caller to apply once the lock is
 * dropped (a settle reads the word afresh, so the last one applies the newest
 * value).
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

/* Take rcv's job off every list and end both endpoints' records: from here no
 * other thread finds it, and the caller works from what it read beforehand.
 */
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

/* Give up a job whose record is detached: both endpoints stay queued, except
 * one with a wake deferred to its claim, which that wake ends
 * (match_release_locked). The receiver goes first (see above). Then match what
 * this left eligible (nothing once a destroy has begun) and drop the job's pin.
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

/* The receive fails with err (its buffers or its info cannot be written); the
 * send stays queued for another receive. Record detached.
 */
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

/* The send fails with err (a source fault, a refused capability); the receiver
 * stays parked for another send. Record detached.
 */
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

/* Whether rcv's job may go on, read under chp->lock: no destroy, no wake
 * deferred to either claim, and both threads still in their own address spaces
 * (a copy must not go on in another space than it began in).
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

/* Hand rcv's job, prepared under the channel lock (msg_copy_prepare_locked), to
 * the copier, and wake it if it is parked. A destroy that began since the
 * channel lock was dropped may already have looked for this channel's jobs: it
 * stored ->destroying before it took msg_copy_slock, so the job is either found
 * by it or sees the flag here and is given up. The priority is read here, under
 * msg_copy_slock and after the sender is marked: a change reported before is
 * read, and one reported after finds the job (msg_copy_prio_changed).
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

    /* A wake deferred to either claim since the matcher took it found no job to
     * hurry (msg_copy_wake_deferred): look for it here, under the same lock.
     */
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

    /* The copier parked in a kernel call that may not have left yet: wait for
     * it to finish parking, as a sender waits for a receiver still parking, and
     * end that wait. Only the thread that took the flag tries, for the wait the
     * copier parked in: a wake from elsewhere that ended it first (the copier
     * is a thread like any other) wins the claim, and the copier, awake, finds
     * the job by itself.
     */
    if (wake) {
        while (__atomic_load_n(&copier->internal_flags, __ATOMIC_ACQUIRE) &
               RTMUX_ITF_WAIT_PENDING)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();
        if (thread_wake_claim(copier, seq))
            ready(copier);
    }
#else
    (void) rcv;
    crash(); /* MATCH_LONG is never chosen without a copier */
#endif
}

/* The job (if any) that thp, a claimed thread, is an endpoint of: its receiver.
 * Under msg_copy_slock.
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

/* A destroy of chp, which thp is queued on (->destroying stored), found thp
 * claimed (its force_ready was deferred): if the claim is a queued job's on
 * chp, give the job up now, so the drain need not wait for the copier to reach
 * it; the deferred wake then ends thp's wait, and the other endpoint is left
 * for the drain. A job a copier call is stepping gives itself up when that step
 * ends (msg_copy_requeue), in that call, on another hart.
 *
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

    /* The wake deferred to thp may have been delivered since, and thp gone on
     * to a job on another channel, which is not this destroy's to end.
     */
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

/* thp's effective priority changed (prio_apply) while it is claimed: if it is
 * an endpoint of a job, the job takes the new priority, a queued job moves to
 * its new bucket, and the copier's loan follows. The caller may hold a lock (a
 * sync chain lock), so the copier is settled later, on this hart
 * (thread_prio_defer_settle).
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
 * lock that claims it): if the claim is a queued job's, move the job ahead of
 * its bucket's payload work. A running job is seen at the end of its step
 * (msg_copy_requeue).
 *
 * Returns whether thp is in a job: no claimer's kernel call is then to be
 * kicked, the copier finds the wake by itself.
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

/* If thp is the msg copier, set its pending loan from its jobs (a SchedSet's
 * resettle, which would otherwise clear it: the copier serves no channel).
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
/* Take the next job for a step, as the running one: the head of the most urgent
 * bucket, which is one a wake waits on if the bucket has any. With none, park
 * act until a job is published, in one decision under the lock: as a receive
 * parks, act stays WAIT_PENDING until it is blocked, and the publisher that
 * takes the flag waits for that and then ends this one wait (thread_wake_claim
 * on the count read here).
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
        /* WAIT_PENDING before the park is published: the publisher that takes
         * the flag waits for it to clear.
         */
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
    thread_wake_open(act); /* one waker may now end this wait */
    unready(act, STATE_INTR);
    cpu_smp_mb();
    ITF_CLR(act, RTMUX_ITF_WAIT_PENDING);
    return NULL;
}

/* The step of rcv's job ended with its cursor saved: put the job back at the
 * end of its bucket (equal jobs take turns a step at a time), on the urgent
 * list if a wake was deferred to either claim meanwhile, unless a destroy has
 * begun, which the job then gives up, as the destroy's cancel may have passed
 * it while it was running.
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

    /* The info first, as the buffered match writes it: it names no capability,
     * so a fault on it fails the receive with nothing visible to anyone. Its
     * msglen is what the copy delivered (args.ms.msglen of the sender), as on
     * the receive path.
     */
    fastmsg_own_as(rcv);
    if (rcv->args.ri.info) {
        fastmsg_fill_rcvinfo(rcv, snd, cop, &rep);
        if (fastmsg_copy_rcvinfo(rcv, rcv->args.ri.info, &rep)) {
            msg_copy_detach(rcv);
            msg_copy_fail_receiver(rcv, snd, chp, EFAULT);
            return;
        }
    }

    /* The last point at which the job can be given up without a trace: the
     * receiver's buffers hold the bytes and the info, which a parked receiver
     * does not look at. A wake deferred to either claim wins, and a destroy
     * gets both back on their queues for its drains. From here on the
     * capability header can make installed ids visible to the receiver's
     * siblings, as on the receive path, and the exchange commits unless the
     * install itself fails.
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

    /* The receiver's space is current, so the copy writes its buffers directly
     * and maps the sender's source, as the receive path does. The cursor is the
     * job's: xfermsg_run resumes from it only for the same threads, vectors,
     * offsets and byte count (and restart links, which nothing but this job
     * touches while both are claimed), and starts over otherwise.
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

/* The msg copier's kernel call (__KSYS_PRIV_MSG_COPY). With a non-NULL argument
 * it registers its caller as the copier, which roottask does once before it
 * serves anything, and lowers it to MSG_COPIER_PRIO (its jobs lend it theirs);
 * any other thread is refused. With NULL it is one step of the most urgent job,
 * or a park with none, and leaves the status alone: the copier ignores it, and
 * a step that yielded has restarted the call with its arguments put back.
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

        /* The copier is a roottask thread that never ends; the pin keeps the
         * pointer good all the same, for publishers that read it without a
         * lock. Its own priority drops to MSG_COPIER_PRIO (its jobs' loans are
         * applied over it as they come), applied at its kernel exit like any
         * settle, so it is not displaced inside this call.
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

    /* A job held between two steps by the copier hold fixture stays queued:
     * this call takes nothing, and gives the hart to the threads waiting there.
     */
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

/* A stepped copy of a send or a receive used its step up and arranged for the
 * call to run again (xfer_yield did the KCALL_RESTART): give up our own side of
 * the transfer and the claim on the queued peer, so that another thread can use
 * the peer in the meantime, and honor a wake that was deferred while the claim
 * was held. The caller returns ENOERROR. The cursor and the restart links stay
 * for the restarted call to resume from. (A reply's client is not queued; its
 * yield gives the claim back with msg_claim_release.)
 */
static void fastmsg_step_yield(channel_t *chp, thread_t *act, thread_t *thp)
{
    END_SMP_XFER_SELF(act);
    msg_claim_abandon(chp, thp);
}

/* Whether an iov array of parts entries, which the kernel reads itself, lies
 * inside the process's boundary and is no longer than a transfer takes. An
 * array with no entry to read passes.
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

/* A message of a few entries that fits the short-message buffer is copied
 * there; one of more entries goes the long way, in steps, whatever its length.
 */
#define SHORT_IOV_MAX 16

/* Copy the bytes of the caller's iov array, which xfer_iov_sum() totalled, into
 * a kernel buffer of exactly that many. Each entry is read once, into a
 * snapshot, and checked against the boundary and against the room left: a
 * sibling thread can rewrite the array after the total was taken, and an entry
 * that grew must not run past the buffer.
 *
 * Returns EOK, or EFAULT when an entry cannot be read, lies outside the
 * boundary, or the array no longer adds up to bytes.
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

/* Handle CPU vm_ops->as implementations that need the kernel locked */
#define SWITCH_AS(as_prp, asp, act) vm_ops->as(as_prp, asp)

static
#if defined(__GNUC__) || defined(__INTEL_COMPILER)
    __inline__
#endif

    /* Look up a connection by coid in a process's fd or side-channel vector.
     *
     * Parameters:
     *   prp  : process whose connection vectors to search
     *   coid : connection id (RTMUX_SIDE_CHANNEL bit selects chancons)
     * Return value: the connect_t, or NULL if the slot is empty/invalid.
     */
    connect_t *rdecl
    inline_lookup_connect(process_t *prp, uint64_t coid, uint64_t *context)
{
    vector_t *vec;
    connect_t *cop = NULL;
    void *ptr;

    if (context)
        *context = coid;
    if (rtmux_cap_generation((rtmux_cap_t) coid) != 0) {
        void *object = NULL;
        uint64_t cap_context = coid;

        if (rtmux_cap_lookup_pin_context(
                &prp->endpoint_caps, (rtmux_cap_t) coid,
                RTMUX_CAP_ENDPOINT_SEND, &object, &cap_context) != EOK)
            return NULL;
        vec =
            (cap_context & RTMUX_SIDE_CHANNEL) ? &prp->chancons : &prp->fdcons;
        kspinlock_lock(&prp->vec_slock);
        cop = vector_lookup2(vec, (unsigned) cap_context & ~RTMUX_SIDE_CHANNEL);
        if (cop != object)
            cop = NULL;
        kspinlock_unlock(&prp->vec_slock);
        (void) rtmux_cap_unpin(&prp->endpoint_caps, (rtmux_cap_t) coid);
        if (context)
            *context = cap_context;
        return cop;
    }

    if (coid & RTMUX_SIDE_CHANNEL) {
        coid &= ~RTMUX_SIDE_CHANNEL;
        vec = &prp->chancons;
    } else {
        vec = &prp->fdcons;
    }
    if (!vec)
        return NULL;

    /* Read the slot under vec_slock, the lock of the connection vectors'
     * mutators. A grow no longer needs it: the array it replaces is freed only
     * after a grace period (vector_retire). What it still orders against is
     * connect_attach, which adds a connection to the vector before it fills in
     * the connection's type, channel and process, and on a later failure
     * removes it and frees it at once, all under vec_slock: a read under the
     * lock sees the slot either empty or holding a connection the attach has
     * finished with.
     */
    kspinlock_lock(&prp->vec_slock);
    /* Do unsigned compare with 'coid' to catch negative values as well */
    if (coid < vec->nentries &&
        VECAND(ptr = VEC(vec, (unsigned) coid), 1) == 0) {
        cop = VECAND(ptr, ~3);
    }
    kspinlock_unlock(&prp->vec_slock);

    return cop;
}

/* Send a message on a connection (msg_sendv kcall).
 *
 * Validates the send/reply iovs, then either hands the message directly to a
 * waiting receiver (transferring data and reply-blocking the sender) or, with
 * no receiver waiting, send-blocks the sender on the channel's send queue and
 * boosts server-thread priorities to avoid inversion. Parameters:
 *   act : the calling (active) thread (the sender)
 *   kap : kcall args (coid, send iov smsg/sparts, reply iov rmsg/rparts)
 * Return value: ENOERROR (reply status reported via KSTATUS); an errno on
 * failure.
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

    /* These are the usual incoming checks
     * - validate connection
     * - get channel pointer
     * - check for cancellation
     */

    /* Runs inside the lookup window ksys_msg_sendv opened. */
    captx.hdr = NULL;
    captx.nxfers = 0;

    /* Lookup src connect. */
    {
        uint64_t cap_context = kap->coid;

        if (!(cop = inline_lookup_connect(actprp, kap->coid, &cap_context)) ||
            cop->type != TYPE_CONNECTION) {
            return EBADF;
        }
        kap->coid = cap_context;
    }
    if ((__atomic_load_n(&cop->rights, __ATOMIC_RELAXED) &
         RTMUX_CAP_ENDPOINT_SEND) == 0)
        return EBADF;
    /* Get dst channel. */
    if (!(chp = cop->channel)) {
        return EBADF;
    }

    _TRACE_COMM_EMIT_SMSG(act, cop, (act->tid << 16) | cop->scoid);

    if ((type != __KSYS_MSG_SENDVNC) && PENDCAN(tls_flags_load(act))) {
        SETKIP_FUNC(act, act->process->canstub);
        return ENOERROR;
    }

    /* The base conditions are now met. If this is a remote IPC connection or a
     * global channel, handle it separately.
     */
    if (chp->flags & RTMUX_FLG_CHF_GLOBAL) {
        /* Global channels not supported in RTMux */
        return ENOSYS;
    }

    /* Take the sender's reference before the sender is published on any queue
     * (the publishing sites below hand it to the queue by clearing *heldp). The
     * wrapper drops it again on every path that does not publish. A sibling's
     * ConnectDetach of the last fd then either sees our reference (its drop is
     * not the last) or ran first, and links == 0 fails the send.
     */
    if (!connect_link_get(cop))
        return EBADF;
    *heldp = cop;

    sender = act;
    msg_request_begin(sender);

    /* Store incoming args */
    if (cop->flags & COF_NETCON) {
        /* Nothing creates a virtual thread yet, so this lookup fails and the
         * send ends here with EINVAL. What follows for sender != act has never
         * run: it checks the caller's addresses against the virtual thread's
         * process, and the long message's header would be read through it too.
         * That is to be settled with whatever adds them.
         */
        RD_PROBE_INT(act, kap->rmsg, sizeof(struct _vtid_info) / sizeof(int));
        sender = (thread_t *) (void *) remote_ipc_vthread(
            (unsigned) kap->rparts, (struct _vtid_info *) (void *) kap->rmsg);
        if (!sender) {
            return EINVAL;
        }
        if (sender->state != STATE_STOPPED)
            crash();
        sender->args.ms.rmsg = kap->rmsg;
        sender->args.ms.rparts = kap->rparts;
        act->args.ms.smsg = kap->smsg;
        act->args.ms.sparts = kap->sparts;
        /* Do this up-front while we have addressabilty */
        remote_srcmsglen =
            (uint32_t) ((struct _vtid_info *) (void *) kap->rmsg)->srcmsglen;
    } else {
        sender->args.ms.coid = (uint32_t) kap->coid;
        sender->args.ms.rmsg = kap->rmsg;
        sender->args.ms.rparts = kap->rparts;
    }

    debug_set_blocked_connect(sender, cop, chp);
    atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);
    /* Make sure the SPECRET_PENDING bit isn't set when we don't need it. */
    ITF_CLR(sender, RTMUX_ITF_SPECRET_PENDING);

    /* The loops below read both arrays themselves: they must lie inside the
     * sender's boundary, as the receive side requires of its own. (For remote
     * IPC rmsg is not an array.)
     */
    if (!fastmsg_iov_array_ok(kap->smsg, kap->sparts, act->process) ||
        (!(cop->flags & COF_NETCON) &&
         !fastmsg_iov_array_ok(kap->rmsg, kap->rparts, act->process)))
        return EFAULT;

    /* Validate incoming IOVs - override for remote IPC - rparts/rmsg have
     * special meaning
     */
    if (cop->flags & COF_NETCON) {
        sender->args.ms.dstmsglen =
            (uint32_t) ((struct _vtid_info *) (void *) kap->rmsg)->dstmsglen;
    } else if (kap->rparts >= 0) {
        size_t len = 0;

        /* The reply vector: total it and check it, in steps. */
        int rc =
            xfer_iov_sum(act, kap->rmsg, kap->rparts, XFER_SCAN_ARRAY, &len);

        if (rc)
            return rc == XFER_CALL_RESTART ? ENOERROR : rc;
        sender->args.ms.dstmsglen = (uint32_t) len;
    } else {
        /* Single part -- validate and store reply address */
        uintptr_t base, last;
        base = (uintptr_t) kap->rmsg;
        last = base + (unsigned) PARTS_TO_LEN(kap->rparts) - 1;
        if ((base > last) ||
            !WITHIN_BOUNDARY(base, last, sender->process->boundary_addr)) {
            /* We know length is non-zero from test above */
            return EFAULT;
        }
        sender->args.ms.dstmsglen = (uint32_t) PARTS_TO_LEN(kap->rparts);
    }


    /* Send IOVs */
    if (kap->sparts < 0) {
        /* Single part -- do the boundary check and copy if short message */
        uintptr_t base, last;
        int len;

        base = (uintptr_t) kap->smsg;
        len = (int) PARTS_TO_LEN(kap->sparts);
        last = base + (unsigned) len - 1;
        if ((base > last) ||
            !WITHIN_BOUNDARY(base, last, sender->process->boundary_addr)) {
            /* We know length is non-zero from test above */
            return EFAULT;
        }
        sender->args.ms.srcmsglen = (uint32_t) len;

        if (len <= sizeof(sender->args.msbuff.buff)) {
            (void) __inline_xfer_memcpy(
                sender->args.msbuff.buff, (char *) base,
                sender->args.msbuff.msglen = (uint32_t) len);
            th_flags = RTMUX_FLG_THR_BUFF_MSG;
        }
    } else if (kap->sparts == 1) {
        /* Single iov_t -- do the boundary check and copy if short message */
        uintptr_t base, last, len;

        base = (uintptr_t) GETIOVBASE(kap->smsg);
        len = GETIOVLEN(kap->smsg);
        last = base + len - 1;
        if (((base > last) ||
             !WITHIN_BOUNDARY(base, last, sender->process->boundary_addr)) &&
            (len != 0)) {
            return EFAULT;
        }
        sender->args.ms.srcmsglen = (uint32_t) len;
        if (len <= sizeof(sender->args.msbuff.buff)) {
            (void) __inline_xfer_memcpy(
                sender->args.msbuff.buff, (char *) base,
                sender->args.ms.msglen = (uint32_t) len);
            th_flags = RTMUX_FLG_THR_BUFF_MSG;
        }
    } else {
        /* An array of several entries (or none): total and check it in steps,
         * the second array of the call.
         */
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

    /* Now that the up-front business is done, we do the actual copy. If this
     * was identified as a short message, we have copied the message into the
     * msgbuff area.
     */

    /* Was there was a waiting thread on the channel? */

    /* Probe chp->receive_queue under chp->lock and atomically *claim* the
     * chosen thp by setting RTMUX_ITF_MSG_DELIVERY before releasing the lock.
     * The claim has two effects:
     *   - other concurrent senders skip thp (the loop below already
     *     skips MSG_DELIVERY entries),
     *   - force_ready on thp defers via force_ready_msgxfer instead
     *     of LINKPRIL_REM'ing it under us (see dispatch.c
     *     STATE_RECEIVE force_ready),
     * so the LINKPRIL_REM at the end of the receiver-found path can no longer
     * find thp's prev.pril cleared under it. The claim is held until the
     * post-xfer LINKPRIL_REM completes, then cleared explicitly AFTER
     * LINKPRIL_REM. The long-message path ends its own side with
     * END_SMP_XFER_SELF, which leaves thp's claim in place.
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

    /* Whether thp takes this message is settled here, under the lock, and thp
     * is not looked at again unless it is claimed. A receiver that waits for
     * notifications only is not claimed, and whoever wakes it (a notification,
     * its timeout) clears RTMUX_ITF_RCVNOTIFICATION as it does: a second look
     * at the flag once the lock is dropped took such a thread, by then running
     * or waiting on something else, for a receiver this send had claimed,
     * copied the message into its buffers, unlinked it again and made it ready
     * a second time.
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
            /* Tight spin: a normal in-flight wait-state transition clears
             * within a handful of iterations. If it never clears (the hang
             * caught at this line under gdb), count spin marks so the wedge is
             * visible in a crash or hang dump. Gated so the normal transient
             * case counts nothing.
             */
            if ((++__wp_spins & 0xFFFFFU) == 0)
                MARK_POTN_INF_LOOP();
            __asm__ volatile("" ::: "memory");
        }
        cpu_smp_mb();
    }
    if (thp) {
        int xferstat;
        /* If an immediate timeout was specified we return immediately. */
        if (IMTO(act, STATE_REPLY)) {
            atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);

            /* Release the MSG_DELIVERY claim acquired at the peek before
             * returning. thp stays on the queue, and a send that queued itself
             * while thp was claimed is matched with it now.
             */
            msg_claim_abandon(chp, thp);
            send_timeout_completed(act);
            return ETIMEDOUT;
        }
        /* Is this a long message? */
        if (th_flags == 0) {
            struct native_cap_status capst;

            sender->args.ms.smsg = kap->smsg;
            sender->args.ms.sparts = kap->sparts;
            thp->args.ms.rmsg = thp->args.ri.rmsg;
            thp->args.ms.rparts = thp->args.ri.rparts;
            START_SMP_XFER(act, thp);
            /* Yes. Transfer the data. */
            xferstat = fastmsg_xfer(thp, act);
            if (xferstat == XFER_RESTART) {
                fastmsg_step_yield(chp, act, thp);
                return ENOERROR;
            }
            sender->args.ms.msglen = act->args.ms.msglen;

            /* thp's MSG_DELIVERY claim must stay set until the LINKPRIL_REM
             * further below; END_SMP_XFER_SELF drops only act's side (the full
             * END_SMP_XFER would clear thp's too and re-open the race a
             * concurrent force_ready could win).
             */
            END_SMP_XFER_SELF(act);
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)

            if (thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) {
                /* MSG_FORCE_RDY means a deferred wakeup is queued; deliver it
                 * and KCALL_RESTART. The claim is dropped in the window that
                 * unlinks thp (force_ready_claimed), so no other sender can be
                 * handed thp in between and have its message overtaken by the
                 * wake.
                 */
                fastmsg_end_claimed(thp, 0);
                KCALL_RESTART(act);
                act->restart = 0;
                return ENOERROR;
            }
            if (act->flags &
                (RTMUX_FLG_THR_SIG_ACTIVE | RTMUX_FLG_THR_CANCELSELF)) {
                /* send is a cancelation point. Release the MSG_DELIVERY claim:
                 * the restart will peek and claim again, and a send queued
                 * meanwhile behind the claim is matched with thp now.
                 */
                msg_claim_abandon(chp, thp);
                KCALL_RESTART(act);
                act->restart = 0;
                return ENOERROR;
            }
#endif

            if (xferstat) {
                /* If sender faulted let him know and abort the operation
                 * without waking up the receiver.
                 */
                if (xferstat & XFER_SRC_FAULT) {
                    goto send_fault;
                }

                /* If receiver faulted, wake him up with an error and fail the
                 * send.
                 */
                goto rcv_fault;
            }

            /* The bytes are across and nothing restarts the call from here:
             * install the capabilities the message names, if any.
             */
            if (!fastmsg_native_cap_finish_long(sender, thp, false, &captx,
                                                &capst, false)) {
                if (capst.fault & XFER_SRC_FAULT)
                    goto send_fault;
                if (capst.fault) {
                    rcv_errno = capst.rcv_err;
                    goto rcv_fault;
                }

                /* The receiver stays queued for another sender, and is matched
                 * with one queued behind this claim; a wake that was deferred
                 * to the claim meanwhile is delivered first.
                 */
                msg_claim_abandon(chp, thp);
                return capst.err;
            }
        } else {
            /* Short message. We do the following:
             * - switch as to receiver
             */
            xferstat = fastmsg_native_cap_install_buffer(
                sender, thp, sender->args.msbuff.buff,
                sender->args.msbuff.msglen, false, &captx);
            if (xferstat) {
                atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);

                /* Refused: the receiver stays queued, as for a long message. */
                msg_claim_abandon(chp, thp);
                return xferstat;
            }
            if (thp->as_prp &&
                thp->as_prp != pcpu_array[get_cpunum()].pc_as_prp) {
                /* Switch to the receiver's address space for the short-message
                 * copy below. The in-kernel-call preemption fence covers the
                 * path.
                 */
                SWITCH_AS(thp->as_prp, &pcpu_array[get_cpunum()].pc_as_prp,
                          act);
            }
            /* - copy message and handle errors */
            if ((xferstat = xfer_cpy_diov(
                     thp, thp->args.ri.rmsg, sender->args.msbuff.buff,
                     thp->args.ri.rparts, sender->args.msbuff.msglen))) {
                /* Has to be a receiver fault; */
                fastmsg_native_cap_rollback(thp, &captx);
                goto rcv_fault;
            }
            atomic_or(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);

            /* Note: below this point, we should NOT reference kap anywhere as
             * kap points to the original as
             */
        }


        /* If the receive specified an info buffer stuff it as well. However, we
         * are not in the address space of the destination thread, we switch now
         */
        thp->restart = NULL;

        if (thp->args.ri.info) {
            struct _msg_info rep;

            /* Fill in rcvinfo Switch to as of receiver. It's already adjusted
             * if short msg.
             */
            if (th_flags == 0) {
                if (thp->as_prp &&
                    thp->as_prp != pcpu_array[get_cpunum()].pc_as_prp) {
                    /* Kernel is already locked so we don't need SWITCH_AS */
                    vm_ops->as(thp->as_prp,
                               &pcpu_array[get_cpunum()].pc_as_prp);
                }
                if (cop->flags & COF_NETCON) {
                    /* Note: have to adjust srcmsglen before stuffing rcvinfo!
                     */
                    sender->args.ms.srcmsglen = remote_srcmsglen;
                }
            }

            /* We can use a fast inline version as we know the thread does not
             * have an unblock pending
             */
            fastmsg_fill_rcvinfo(thp, sender, cop, &rep); /* thp receives */

            /* RUSH: Adjust msglen in better fashion... */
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
         * forced wake until block_and_ready has displaced the sender.
         */
        ITF_SET(sender, RTMUX_ITF_WAIT_PENDING);
        kspinlock_lock(&chp->lock);
        LINKPRIL_REM(thp);
        RECEIVER_TAKEN(thp);
        sender->state = STATE_REPLY;
        LINKPRIL_BEG(chp->reply_queue, sender, thread_t);

        /* The delivery completes the receive, so it supersedes a wake that was
         * deferred to this claim, as a reply supersedes one for its client. The
         * receiver's status is stored here, under the lock that
         * force_ready_msgxfer writes its own under, so a deferred wake cannot
         * leave its error where the rcvid belongs.
         */
        SETKSTATUS(thp, (sender->tid << 16) | cop->scoid);
        if (sender == act)
            msg_request_received(thp, sender, cop);
        ITF_CLR(thp, RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_MSG_FORCE_RDY);

        /* The receiver's pending loan starts again from the queue, here under
         * the lock, so a send or notification queued once it is dropped raises
         * it afterwards rather than being overwritten.
         */
        thread_set_pend_loan(thp, channel_pending_loan_locked(chp));
        kspinlock_unlock(&chp->lock);
        inject_send_handoff_window(thp->process);

        sender->args.ms.server = thp;
        thp->client = sender;

        /* Check fast path conditions - no timeouts, no remote IPC, no sporadic.
         * We can inline the block_and_ready()
         */
        if ((sender->timeout_flags == 0) && (thp->timeout_flags == 0) &&
            !(cop->flags & COF_NETCON) &&
            !(chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) &&
            !IS_SCHED_SS(sender)) {
            /* By default the receiver runs with message driven priority: the
             * sender lends its priority for the request (thp->client was set
             * above), and the pending loan set under the lock covers what is
             * queued behind it. thp is on no queue, so store the effective
             * priority directly; settle below reconciles a loan change that
             * raced the store.
             */
            thread_lend_msg(thp, sender->priority, true);
            thp->priority = (uint8_t) thread_effective_prio(thp);
            thp->dpp = sender->dpp;
            CRITICAL_INHERIT(thp, sender);

            _TRACE_TH_EMIT_STATE(sender, REPLY);
#if defined(INLINE_BLOCKANDREADY)

            /* This is an inline version of block an ready We can use this for
             * non-SMP (no runmask). This also works for AP as we inherit the
             * partition
             */
            thp->next.thread = NULL;
            thp->prev.thread = NULL;
            /* thp->restart = NULL; */

            /* Direct sender->receiver switch: bill the sender (still this
             * hart's active thread), stamp its timestamp_last_block, and start
             * the receiver's stretch at the same time. Interrupts off, as on
             * every billing path: a tick nested in the bill would bill the same
             * stretch again.
             */
            {
                unsigned long sie = interrupt_save();

                sched_account_switch(thp);

                /* A wakeup like block_and_ready's: end the RECEIVE wait for
                 * force_ready_wait.
                 */
                thread_note_wakeup(thp);
                set_active_thread(get_cpunum(), thp);
                interrupt_restore(sie);
            }
            thp->state = STATE_RUNNING;

            /* @@@ Hmm. This inline version of block_and_ready() may cause a
             * small critical-accounting inaccuracy. Update runcpu to this CPU.
             * A stale runcpu would break unready's displaced-old-active
             * discrimination: a thread receiving a message via this inline path
             * runs on this CPU, so a later unready that compares thp->runcpu
             * against the current CPU must see them agree.
             */
            thp->runcpu = get_cpunum();
            _TRACE_TH_EMIT_STATE(thp, RUNNING);
#else
            block_and_ready(thp);
#endif
            thread_prio_settle(thp);
        } else {
            if ((chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) == 0) {
                /* By default the receiver runs with message driven priority. */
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
                    /* #### Note: use remote_srcmsglen saved above before we
                     * switch as
                     */
                    sender->args.ms.srcmsglen = remote_srcmsglen;
                }

                SETKSTATUS(thp, (sender->args.ms.rparts << 16) | cop->scoid);
                ready(thp);
                inject_netcon_ready_window(act->process);
            } else {
                block_and_ready(thp);
            }

            /* No timeout is armed for thp here. Its receive is over, and it
             * waits for no reply of this exchange: a REPLY timeout of its own
             * is armed by its own send. Readied above, it may already be
             * blocked in such a send on another hart, and an arm from here,
             * with no claim on it, could bind a timer to a wait that ended
             * meanwhile.
             */
            inject_netcon_ready_passed();
        }

        /* Block the active thread and ready the receiver thread */
        sender->blocked_on = cop;
        IPC_BLK(sender);

        *heldp = NULL; /* the reply-side drop releases it */

        /* Hardware SMP fence pairs with the spin-wait + fence in
         * ksys_msg_replyv (and any other waker that observes sender's
         * STATE_REPLY). The fence ensures the state / blocked_on /
         * on-reply_queue writes above are visible to other CPUs before
         * WAIT_PENDING goes back to 0.
         */
        cpu_smp_mb();
        ITF_CLR(sender, RTMUX_ITF_WAIT_PENDING);

        /* A reply timeout whose deadline passed during the block was captured
         * (timeout_start_impl defers while WAIT_PENDING is set, since inline
         * force_ready would spin on our own bit). Deliver it now that the
         * sender is fully linked.
         */
        timeout_deferred_fire();

        return ENOERROR;
    }

    /* No-one waiting for a msg If a normal thread
     *     Block the active thread
     *     Link the now send blocked thread into the reply queue
     * If a remote IPC thread send
     *     Link the passed vthread into the reply queue
     * Boost the servers priority to the clients if needed.
     */
    if (th_flags == 0) {
        sender->args.ms.smsg = kap->smsg;
        sender->args.ms.sparts = kap->sparts;
        /* FUTURE: Make copy of send IOVs */
    } else {
        atomic_or(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);
    }


    if (IMTO(sender, STATE_SEND)) {
        send_timeout_completed(sender);
        atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);
        return ETIMEDOUT;
    }


    /* Set WAIT_PENDING on the sender BEFORE the state = STATE_SEND →
     * pril_add(send_queue) transition. Cleared with a fence after pril_add
     * below. Pairs with the WAIT_PENDING spin in dispatch.c's force_ready
     * STATE_SEND case and any other waker walking chp->send_queue. Without
     * this, a concurrent force_ready on the sender while its state is set but
     * it is not yet on send_queue would call LINKPRIL_REM through a stale prev
     * pointer and corrupt the pril list.
     */
    ITF_SET(sender, RTMUX_ITF_WAIT_PENDING);

    /* Incoming remote IPC send. We use vtid passed in kap->rparts and
     * _vtid_info passed in kap->rmsg
     */
    if (cop->flags & COF_NETCON) {
        if (sender->flags & RTMUX_FLG_THR_BUFF_MSG) {
            SETKSTATUS(act, 1);
        } else {
            /* Return zero telling the remote IPC service we still need the send
             * data. A _NOTIFICATION_CODE_NET_ACK will be sent later when the
             * receive completes.
             */
            sender->args.ms.srcmsglen = remote_srcmsglen;
            SETKSTATUS(act, 0);
        }
        sender->state = STATE_SEND;
        snap_time(&sender->timestamp_last_block, 0);
        _TRACE_TH_EMIT_STATE(sender, SEND);
        sender->blocked_on = cop;
        IPC_BLK(sender);
        /* Queue mutation under chp->lock */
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
        pril_add(&chp->send_queue, sender);
        kspinlock_unlock(&chp->lock);
        inject_remote_reach(REMOTE_NETCON_QUEUED);
    } else {
        /* Don't allow any msg_send's to processes that are dying. Only have to
         * check here because of code in nano_signal.c
         * - check the comment where we turn on the RTMUX_FLG_PROC_COREDUMP
         * flag.
         */
        if (chp->process->flags &
            (RTMUX_FLG_PROC_TERMING | RTMUX_FLG_PROC_ZOMBIE |
             RTMUX_FLG_PROC_COREDUMP)) {
            ITF_CLR(sender, RTMUX_ITF_WAIT_PENDING);
            return ENXIO;
        }

        /* Re-check receive_queue under the SAME chp->lock window as pril_add.
         * Between our early peek and now, a receiver may have arrived, scanned
         * send_queue (still empty), and parked itself on receive_queue. Without
         * this re-check both sides end up blocked with no waker.
         *
         * The re-check + pril_add must be atomic under one slock acquisition;
         * dropping and re-acquiring would leave the same TOCTOU open. unready()
         * is moved to AFTER pril_add (still outside the slock window — locking
         * convention keeps CHANNEL > SCHED). Receivers that pick our entry off
         * send_queue spin on RTMUX_ITF_WAIT_PENDING (see the post-claim spin in
         * ksys_msg_receivev) until the unready settles, then observe a fully
         * coherent sender.
         *
         * blocked_on is set AFTER unready: unready→block() clears blocked_on to
         * NULL for non-STOPPED states. Setting it before unready would be
         * silently wiped; receivers waiting on WAIT_PENDING would then read a
         * NULL blocked_on. The WAIT_PENDING bridge keeps both fields (state,
         * blocked_on) invisible to wakers until the bit clears.
         */
        kspinlock_lock(&chp->lock);
        if (chp->destroying || cop->channel != chp) {
            kspinlock_unlock(&chp->lock);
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
                /* Receiver showed up. Abandon the send-block path and
                 * KCALL_RESTART so the kcall re-runs and takes the matching
                 * path. Safe: sender hasn't been unready'd yet, state is still
                 * RUNNING.
                 */
                kspinlock_unlock(&chp->lock);
                ITF_CLR(sender, RTMUX_ITF_WAIT_PENDING);
                atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);
                KCALL_RESTART(act);
                return ENOERROR;
            }
            pril_add(&chp->send_queue, sender);
        }
        kspinlock_unlock(&chp->lock);

        /* Now actually take sender off the runnable queue. In the window
         * between pril_add and unready, sender is on send_queue with state
         * still RUNNING; receivers that pick it up spin on WAIT_PENDING below
         * before reading state. Can't use block(), because 'sender' might not
         * actually be the actives[get_cpunum()] anymore...
         */
        unready(sender, STATE_SEND);

        /* Set blocked_on AFTER unready (block() inside unready cleared it to
         * NULL). WAIT_PENDING spinners haven't woken yet, so the read of
         * blocked_on after they exit the spin sees this assignment.
         */
        sender->blocked_on = cop;
        IPC_BLK(sender);
    }

    *heldp = NULL; /* the reply-side drop releases it */

    /* Hardware fence then clear WAIT_PENDING. All sender writes (state,
     * blocked_on, on send_queue) are now visible to any waker spinning on the
     * bit before they observe its 1→0 transition.
     */
    cpu_smp_mb();
    ITF_CLR(sender, RTMUX_ITF_WAIT_PENDING);
    inject_send_lend_window(chp->process);

    /* To prevent priority inversion, lend the pending send to the threads that
     * last received on this channel until they next receive or reply, without
     * critical-event state (channel_lend_pending). The raise is made under
     * chp->lock and capped at the queue head, so a send received meanwhile
     * lends nothing.
     */
    if ((chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY) == 0)
        channel_lend_pending(chp, sender->priority, true);

    /* Deliver a send timeout that expired while arming (see the REPLY path),
     * then match. The send is published: a receiver that was claimed when the
     * re-check above stepped over it may have been given up since, while this
     * sender was still WAIT_PENDING and so passed over by that release's match,
     * and is matched now, under the lock that orders the two. The timeout comes
     * first, as it expired before the send could be matched. Its wake drops
     * this send's connection link, the last one if a sibling closed the fd, and
     * the free that follows waits out the grace period that keeps chp allocated
     * for the match: chp is pinned across both.
     */
    kspinlock_lock(&chp->lock);
    if (channel_match_pin_locked(chp)) {
        kspinlock_unlock(&chp->lock);
        timeout_deferred_fire();
        msg_channel_match(chp);
        channel_match_unpin(chp);
    } else {
        /* A destroy is under way: nothing to match, and its drain wakes us. */
        kspinlock_unlock(&chp->lock);
        timeout_deferred_fire();
    }

    return ENOERROR;

send_fault:
    atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);

    /* The receiver was never unlinked (the fault was on the sender's side) and
     * stays queued for another sender: give the claim up, deliver a wake that
     * was deferred to it meanwhile, and match it with a send queued behind it.
     */
    msg_claim_abandon(chp, thp);
    return EFAULT;

rcv_fault:
    /* The receiver is failed: it keeps none of the capabilities installed for
     * this message.
     */
    fastmsg_native_cap_rollback(thp, &captx);
    atomic_clr(&sender->flags, RTMUX_FLG_THR_BUFF_MSG);

    /* End the receive with the error, the claim dropped in the window that
     * unlinks it. A wake deferred to the claim meanwhile wins and is delivered
     * instead, rather than leaving its status over this one and its
     * MSG_FORCE_RDY on a thread that is no longer waiting.
     */
    (void) force_ready_claimed(thp, (unsigned) rcv_errno);

    /* Restart the kernel call - same behavior as receive path */
    KCALL_RESTART(act);

    return ENOERROR;
}


/* msg_sendv kcall: sendv_body() inside a lookup window, with the sender's
 * connection reference released on every path that did not publish the sender.
 */
int kdecl ksys_msg_sendv(thread_t *act, struct kcall_args_msg_sendv *kap)
{
    connect_t *held = NULL;
    int r;

    /* Open a connobj_rcu read section for sendv_body's cop/chp deref window.
     * vec_slock around the vector_lookup (in inline_lookup_connect) protects
     * the vector_add/grow path, but once it is dropped a concurrent
     * ksys_channel_destroy can vector_rem + rcu_sched_synchronize + object_free
     * the chp out from under the send, leaving cop->channel pointing at
     * recycled heap memory. It uses the same per-CPU nesting guard as
     * lookup_rcvid, and trap exit closes it, unless the free below does first.
     */
    lookup_rcvid_open();
    r = sendv_body(act, kap, &held);

    /* The last reference of a connection whose channel is gone: this drop won
     * connect_reap_claim, so nothing else will free it. Nothing past here uses
     * what the window covers, so close it before the free; the free's grace
     * period waits for the other harts, as ksys_connect_detach's does.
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

    /* The read section keeps chp from being freed between the lookup and its
     * lock, as it does for a receive.
     */
    rcu_read_lock(&connobj_rcu);
    kspinlock_lock(lookup_lock);
    chp = vector_lookup(chvec, chid);
    kspinlock_unlock(lookup_lock);
    if (!chp || chp->type != TYPE_CHANNEL || chp->chid != last) {
        thread_set_pend_loan_on(thp, last, 0);
    } else {
        /* Under chp->lock, so a send queued meanwhile raises after it. A
         * receive on another channel since the read above ended the loan and
         * owns the word now, which the set leaves alone.
         */
        kspinlock_lock(&chp->lock);
        thread_set_pend_loan_on(thp, last, channel_pending_loan_locked(chp));
        kspinlock_unlock(&chp->lock);
    }
    rcu_read_unlock(&connobj_rcu);
}

/* A received notification lends its priority to its receiver until the next
 * receive; a fixed-priority channel lends nothing and drops a loan left from an
 * earlier receive. Either way the receiver moves to its process's default
 * partition, as message-driven priority always did.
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

/* Send a notification on a connection (msg_send_notification kcall).
 *
 * Checks send permission, then either delivers the notification directly to a
 * waiting receiver in the right address space (short-circuit) or enqueues it
 * via notification_deliver. Parameters:
 *   act : the calling (active) thread
 *   kap : kcall args (coid, priority, notification code, notification value)
 * Return value: EOK on success; an errno on failure.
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

    /* Channel-queue exclusion stays under chp->lock; the MSG_DELIVERY claim
     * used by sendv is not needed here because notification delivery doesn't
     * reuse the receiver's reply path.
     *
     * Open a connobj_rcu read section before lookup_connect so the chp (=
     * cop->channel) we lock/queue on below cannot be freed by a concurrent
     * _channel_destroy (which rcu_sched_synchronize()s before object_free).
     * Mirrors ksys_msg_sendv; lookup_rcvid_release closes the nested guard at
     * trap exit.
     */
    lookup_rcvid_open();

    if (!(cop = lookup_connect(kap->coid)) || cop->type != TYPE_CONNECTION ||
        !(chp = cop->channel)) {
        return EBADF;
    }
    if ((__atomic_load_n(&cop->rights, __ATOMIC_RELAXED) &
         RTMUX_CAP_ENDPOINT_SEND) == 0)
        return EBADF;

    /* No notification reaches a global channel, as no message does. */
    if (chp->flags & RTMUX_FLG_CHF_GLOBAL)
        return ENOSYS;

    /* The code is kept as 8 signed bits, and the negative ones belong to the
     * kernel (unblock, disconnect, signal) and to the channel's own process
     * (roottask's process events), so another process may send only codes that
     * stay in the user range, or it could forge them.
     */
    if (notification_code_foreign(chp, act->process, kap->code))
        return EINVAL;

    prio = (kap->priority == -1)
               ? act->priority
               : ((unsigned) kap->priority & RTMUX_NOTIFICATION_PRIORITY_MASK);

    /* Priority 0 is refused whichever way the notification goes, the direct
     * hand-off to a waiting receiver below as well as the queue.
     */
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

    /* Notification over the remote IPC service. */
    if (chp == remote_ipc.chp) {
        _TRACE_COMM_EMIT_SNOTIFICATION(act, cop, cop->scoid, prio);
        status = remote_ipc_notify(act, cop, (unsigned) kap->coid, prio,
                                   kap->code, kap->value);
        return status;
    }

    /* If we have a receive thread on the channel, and there is no other pending
     * notification (think notification prio inversion), we can take the
     * shortcut of delivering directly.
     */
    _TRACE_COMM_EMIT_SNOTIFICATION(act, cop, cop->scoid | RTMUX_SIDE_CHANNEL,
                                   prio);

    /* Short-circuit probe (receive_queue + send_queue) under chp->lock;
     * WAIT_PENDING spin-wait on the picked thp outside the lock.
     */
    {
        int short_circuit;
        kspinlock_lock(&chp->lock);

        /* Same ->destroying guard as the send paths, so a channel being
         * destroyed or a stale connection fails with ESRCH before the
         * short-circuit picks anything. notification_deliver() re-checks
         * ->destroying in its own queueing window.
         */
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

        /* Claim the chosen thp before dropping chp->lock — without it a
         * concurrent sender on another CPU picks the same receiver and
         * double-unlinks it at LINKPRIL_REM. Mirrors notification_deliver().
         */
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
            /* Receive thread waiting with right as -- short-circuit
             * notification delivery
             */

            ITF_CLR(thp, RTMUX_ITF_RCVNOTIFICATION);
            thp->restart = NULL;
            /* Yes. Transfer the data. */
            status =
                xfernotification(thp, thp->args.ri.rmsg, thp->args.ri.rparts,
                                 (uint32_t) kap->code, (uintptr_t) kap->value,
                                 (int32_t) (cop->scoid | RTMUX_SIDE_CHANNEL));

            /* If the receiver asked for a msg_info, then stuff it right now
             * since we're in the right as from the test above
             */
            if (status == 0 && thp->args.ri.info) {
                struct _msg_info rep;

                get_rcvinfo(act, -1, cop, &rep);
                status = fastmsg_copy_rcvinfo(thp, thp->args.ri.info, &rep);
            }


            SETKSTATUS(thp, 0);

            if (status)
                kcall_err(thp, EFAULT);
            else
                msg_notification_received(thp, 0, 0, 0); /* no rcvid in it */

            /* Unlink receive thread from the receive queue and ready it. Queue
             * mutation under chp->lock
             */
            kspinlock_lock(&chp->lock);
            LINKPRIL_REM(thp);
            RECEIVER_TAKEN(thp);
#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
            atomic_clr((volatile unsigned *) &thp->internal_flags,
                       RTMUX_ITF_MSG_DELIVERY);
#endif
            kspinlock_unlock(&chp->lock);

            notification_lend(thp, chp, prio);

            /* Note - since this is a user-delivered notification, it cannot
             * have the VTID flag on @@Add assert
             */
            ready(thp);

            return status ? EFAULT : EOK;

        } else {
            /* Express "use the non-critical heap for any notification
             * allocation" via the per-CPU soul_alloc_override slot — each CPU's
             * intent lives in its own slot, with no shared state mutated. See
             * lock.h.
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
                        : 0);
                pcpu_array[cpu].pc_soul_alloc_override = SOUL_OVERRIDE_NONE;
            }

            if (status) {
                return status;
            }
        }
    } /* close short_circuit scope */

    return EOK;
}

/* Receive a message or notification from a channel (msg_receivev /
 * msg_receive_notificationv kcall).
 *
 * Validates the receive iovs, then either consumes a queued notification, picks
 * up a send-blocked sender (transferring its message and reply-blocking it),
 * bounces a timed-out sender, or blocks the caller on the channel's receive
 * queue when nothing is pending. Parameters:
 *   act : the calling (active) thread (the server)
 *   kap : kcall args (chid, receive iov rmsg/rparts, info buffer)
 * Return value: EOK / ENOERROR per the path taken; an errno on failure.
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

    /* Channel-queue exclusion stays under chp->lock; sender-thread claim under
     * MSG_DELIVERY (probe-and-claim).
     */

    /* Used for priority boost. A loan lent for the channel served before ends
     * here, settled at kernel exit.
     */
    if (thread_serve_channel(act, kap->chid))
        thread_prio_defer_settle(act);
    chid = (unsigned) kap->chid;
    chvec = &act->process->chancons;

    /* Open a connobj_rcu read section so the receiver's own chp (looked up
     * below) can't be freed by a concurrent channel destroy during the
     * chp->lock window. The trap-exit lookup_rcvid_release closes it; RTMux's
     * block() only marks the blocked state (the real switch is at kernel_exit,
     * after the release), so this is safe across a receive block.
     */
    lookup_rcvid_open();

    /* Take the appropriate vector slock for the vector_lookup: prp->vec_slock
     * for the per-process case, global_channel_slock for the global directory.
     * Both are PROCVEC class, distinct instances. Held only across the lookup
     * itself — once chp is in hand, chp->lock takes over for the receive_queue
     * / send_queue mutations below. This closes the cross-CPU race against
     * ksys_channel_destroy's vector_rem on the same global_channel_vector.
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

        /* NOTE: Make sure the receive info pointer is valid. Note that we need
         * some extra checks in the mainline when filling in the rcvinfo (this
         * is no longer done in specret).
         *
         * Note: we don't probe the whole buffer, rather touch start and end,
         * which is faster and sufficient
         */
        WR_PROBE_INT(act, kap->info, 1);
        WR_PROBE_INT(act, &kap->info->endpoint_cap,
                     sizeof(kap->info->endpoint_cap) / sizeof(int));
    }

    if (chp->flags & RTMUX_FLG_CHF_GLOBAL) {
        /* Global channels not supported in RTMux */
        return ENOSYS;
    }

    /* Validate incoming IOVs and calculate receive length */
    if (kap->rparts >= 0) {
        size_t len = 0;

        /* The array must lie inside the caller's space, entries included; its
         * total is the room the receive has, used for msginfo.
         */
        int rc =
            xfer_iov_sum(act, kap->rmsg, kap->rparts, XFER_SCAN_ARRAY, &len);

        if (rc)
            return rc == XFER_CALL_RESTART ? ENOERROR : rc;
        act->args.ms.srcmsglen = (uint32_t) len;
    } else {
        /* Single part -- validate receive address */
        uintptr_t base, last;
        base = (uintptr_t) kap->rmsg;
        last = base + (unsigned) PARTS_TO_LEN(kap->rparts) - 1;
        if ((base > last) ||
            !WITHIN_BOUNDARY(base, last, act->process->boundary_addr)) {
            /* We know length is non-zero from test above */
            return EFAULT;
        }
        act->args.ms.srcmsglen = (uint32_t) PARTS_TO_LEN(kap->rparts);
    }


    /* Probe + claim atomic under one chp->lock window.
     *
     * The single slock acquisition does:
     *   - pril_first(send_queue)
     *   - skip entries with RTMUX_ITF_MSG_DELIVERY set
     *     (already claimed by another receiver)
     *   - for RECEIVENOTIFICATIONV: skip non-notification entries (also
     * re-skipping claimed)
     *   - if a notification matches: snapshot notification fields into locals
     * and notification_remove (the notification pointer is invalid after the
     * drop)
     *   - if a thread sender matches and is NOT marked IMTO: claim it
     *     via START_SMP_XFER (sets MSG_DELIVERY).  IMTO senders are
     *     left in queue unclaimed; the IMTO branch outside the slock
     *     pins the sender and calls force_ready_wait on the captured wait.
     *
     * After the drop, no other receiver will pick up our notification (it's
     * removed) or our claimed sender (MSG_DELIVERY blocks them at the skip-loop
     * above), so the heavy xfermsg / xfernotification work runs lock-free
     * without racing the queue.
     *
     * force_ready is NOT callable under chp->lock: force_ready takes chp->lock
     * itself for STATE_RECEIVE / REPLY / SEND. Hence the IMTO bounce is done
     * outside the window, with thp pinned and the captured wait sequence passed
     * to force_ready_wait.
     */
    int notification_chosen = 0;
    int notification_code = 0;
    uintptr_t notification_value = 0;
    intptr_t notification_id = 0;
    uint64_t notification_gen = 0;
    unsigned notification_priority = 0;
    thread_t *vnotification_origin = NULL;
    int imto_bounce = 0;
    uint32_t imto_seq = 0;

restart_recv:
    notification_chosen = 0;
    imto_bounce = 0;
    vnotification_origin = NULL;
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
            if (type == TYPE_VNOTIFICATION)
                vnotification_origin = (thread_t *) pup->id;

            /* notification_remove may free pup; locals above are the survivors
             * of the slock drop.
             */
            notification_remove(chp, pup);
            /* Under chp->lock, so a send queued meanwhile raises after it. */
            thread_set_pend_loan(act, channel_pending_loan_locked(chp));
        } else if (type == TYPE_THREAD && IMTO(thp, STATE_REPLY)) {
            /* Only real threads arm a local timeout; vthread souls have no wake
             * sequence or lifetime pin and must not be read as threads. Don't
             * claim — leave for force_ready outside the lock.
             */
            if (tthread_pin(thp) == EOK) {
                imto_seq = thread_wake_seq(thp);
                imto_bounce = 1;
            } else {
                /* The pin count is saturated; nothing has been claimed. */
                kspinlock_unlock(&chp->lock);
                return EAGAIN;
            }
        } else {
            /* Thread sender — atomic claim via MSG_DELIVERY. */
            START_SMP_XFER(act, thp);
        }
    }
    kspinlock_unlock(&chp->lock);

    /* Once we have claimed a thread sender via MSG_DELIVERY, wait for its
     * WAIT_PENDING bridge bit to clear before reading its state / blocked_on /
     * xfer fields. The sender's path (ksys_msg_sendv no-receiver branch)
     * pril_adds BEFORE unreadying, so there is a brief window where thp is on
     * send_queue with state still RUNNING — we must wait it out or the
     * post-xfer state transition (REPLY vs NET_REPLY) routes wrong. The IMTO
     * case waits separately below while holding a lifetime pin.
     */
    if (thp && !notification_chosen && !imto_bounce) {
        while (thp->internal_flags & RTMUX_ITF_WAIT_PENDING)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();

        /* A sender that is claimed and on the send queue is blocked on its
         * connection, so a NULL here is not expected; it was seen once all the
         * same (a load fault on cop->flags in fastmsg_fill_rcvinfo). Nothing is
         * delivered from a sender in that state: give it up, before anything is
         * copied or installed, and look at the queue again.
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

        if (xferstat == 0 && vnotification_origin && kap->info) {
            struct _msg_info rep;

            get_rcvinfo(vnotification_origin, -1,
                        vnotification_origin->blocked_on, &rep);
            xferstat = fastmsg_copy_rcvinfo(act, kap->info, &rep);
        }

        act->timeout_flags = 0;

        /* By default the receiver runs with message driven priority. RUSH: Fix
         * for partition inheritance Drop the client link before the new loan,
         * so a REPLY propagation from that client sees the new generation
         * (thread_lend_msg).
         */
        (void) thread_disown_client(act);
        if (xferstat)
            kcall_err(act, EFAULT);
        else {
            /* What act holds now is this notification: the request an unblock
             * notification was made for, and no rcvid otherwise.
             */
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
               thread_wake_seq(thp) == imto_seq)
            __asm__ volatile("" ::: "memory");
        cpu_smp_mb();
        inject_imto_bounce_stall(thp);
        (void) force_ready_wait(thp, ETIMEDOUT | _FORCE_LOCAL_TIMEOUT,
                                imto_seq); /* re-probe either way */
        tthread_unpin(thp);

        /* The wake can free the sender's connection and wait out the grace
         * period that keeps chp allocated (fastmsg_end_claimed): look the
         * channel up again.
         */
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

        /* thp has been claimed (MSG_DELIVERY set) under channel_slock above;
         * from here on it's exclusively ours.
         */

        /* thp's MSG_DELIVERY was set under chp->lock above; START_SMP_XFER
         * below is idempotent for thp. The matching END_SMP_XFER runs in the
         * final chp->lock window after the pril_rem, keeping thp claimed for
         * the whole send_queue -> reply_queue transition so a concurrent
         * receiver cannot pick thp off send_queue between our xfer and our
         * pril_rem.
         */
        if (thp->flags & RTMUX_FLG_THR_BUFF_MSG) {
            /* Parse and translate a copy: a receive that fails after the
             * install leaves the sender queued for another receiver, with its
             * buffer as it sent it (an all-optional transfer that does not fit
             * here clears nxfers, which no rollback undoes). The translated
             * copy replaces the buffer when the exchange commits, for the
             * server's later reads of it.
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
                /* Sender was force_ready'd by another CPU during our xfer
                 * (e.g., channel destroy). Complete the deferred force_ready,
                 * with the claim dropped in the window that unlinks thp, and
                 * restart.
                 */
                END_SMP_XFER_SELF(act);
                fastmsg_end_claimed(thp, 0);
                KCALL_RESTART(act);
                act->restart = 0;
                return ENOERROR;
            }
            if (act->flags &
                (RTMUX_FLG_THR_SIG_ACTIVE | RTMUX_FLG_THR_CANCELSELF)) {
                /* thp stays queued: a receiver that parked while this one held
                 * it is matched with it now.
                 */
                END_SMP_XFER_SELF(act);
                msg_claim_abandon(chp, thp);
                KCALL_RESTART(act);
                act->restart = 0;
                return ENOERROR;
            }
#endif

            /* The bytes are across and nothing restarts the call from here:
             * install the capabilities the message names, if any.
             */
            if (!xferstat && !fastmsg_native_cap_finish_long(
                                 thp, act, false, &captx, &capst, false)) {
                xferstat = capst.fault;
                capstat = capst.err;
                rcv_errno = capst.rcv_err;
            }
        }

        if (capstat != EOK) {
            /* The send is refused. thp keeps the claim until the window that
             * unlinks it, so no other receiver takes it in between and has its
             * reply wait ended with this error instead.
             */
            END_SMP_XFER_SELF(act);
            fastmsg_end_claimed(thp, (unsigned) capstat);
            return fastmsg_receive_again(act);
        }

        if (xferstat) {
            fastmsg_native_cap_rollback(act, &captx);

            /* Drop our side. A send fault ends the sender's wait, with the
             * claim dropped in the window that unlinks it (as for a refusal
             * above); a fault on our side fails this receive, with EFAULT or
             * with EINVAL for a vector too sparse at its head, while the sender
             * stays send-blocked and is matched with a receiver that parked
             * while we held it.
             */
            END_SMP_XFER_SELF(act);

            /* Only a send fault will unblock the sender. */
            if (xferstat & XFER_SRC_FAULT) {
                /* Let sender know it faulted and restart receive. */
                fastmsg_end_claimed(thp, EFAULT);
                return fastmsg_receive_again(act);
            }
            msg_claim_abandon(chp, thp);

            if (thread_disown_client(act))
                thread_prio_defer_settle(act);

            /* Let receiver and sender know reason for fault. */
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
            /* It went since the check after the claim: undo what the delivery
             * did for the receiver and start again.
             */
            inject_note_queued_null(thp);
            fastmsg_native_cap_rollback(act, &captx);
            fastmsg_step_yield(chp, act, thp);
            KCALL_RESTART(act);
            act->restart = NULL;
            return ENOERROR;
        }
        if (thp->args.ms.srcmsglen == ~0U) {
            /* This should never occur with the new code */
            crash();
            /* NOTREACHED */
            thp->args.ms.srcmsglen = thp->args.ms.msglen;
        }

        /* If the receive specified an info buffer stuff it as well.
         * thp->args.ms.msglen was set by xfermsg
         */
        if (kap->info) {
            /*  get_rcvinfo(thp, -1, cop, kap->info); */
            fastmsg_fill_rcvinfo(act, thp, cop, kap->info);
            if (thp->flags & RTMUX_FLG_THR_BUFF_MSG) {
                if (kap->info->msglen > act->args.ms.srcmsglen)
                    kap->info->msglen = act->args.ms.srcmsglen;
            }
        }

        _TRACE_COMM_IPC_RET(act);
        act->timeout_flags = 0;
        act->restart = NULL;

        /* Because RTMUX_FLG_THR_RCVINFO and RTMUX_FLG_THR_SHORT_MSG will not be
         * set, set this to NULL
         */
        thp->restart = NULL;

        (void) thread_disown_client(act);
        thp->args.ms.server = act;
        act->client = thp;

        /* pril_rem off send_queue, state transition, LINKPRIL_BEG onto
         * reply_queue, AND END_SMP_XFER (clear MSG_DELIVERY claim +
         * act->blocked_on) — all under one chp->lock window.
         *
         * The unclaim happens *after* pril_rem so the entire send_queue →
         * reply_queue transition is atomic for any concurrent receiver: while
         * thp is on send_queue, it carries MSG_DELIVERY (skipped by other
         * probes); once pril_rem'd, it's no longer on send_queue, so other
         * probes simply don't find it; clearing MSG_DELIVERY at that point is
         * safe.
         */
        kspinlock_lock(&chp->lock);
        pril_rem(&chp->send_queue, thp);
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

        /* The sender blocked in SEND before any receiver was waiting, so its
         * reply timeout was not armed (timeout_start only arms for the state
         * the thread blocks in). It is reply-blocked now: arm it, or a timed
         * wait whose server was busy at send time waits for the reply forever.
         * A sender that already armed a SEND|REPLY timeout keeps its timer
         * (TIMEOUT_ACTIVE guard).
         *
         * Arm it while the claim is still held. A reply then finds the sender
         * claimed and restarts, and any other wake (a signal, a teardown, the
         * timer itself) is deferred to the claim and taken over below, so no
         * wake can end the wait between the arm's look at it and the timer's
         * activation; armed after the claim is dropped, a wake on another hart
         * could, and the arm left an active timer on a thread that had moved
         * on, which its next __timer_timeout() trips over. The channel lock is
         * dropped around the arm, as it ranks above the timer wheel lock, and
         * an expired deadline fires inline: its wake is deferred to the claim
         * like any other.
         */
        if (!(thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) &&
            (thp->timeout_flags & RTMUX_TIMEOUT_REPLY)) {
            kspinlock_unlock(&chp->lock);
            timeout_start(thp);
            kspinlock_lock(&chp->lock);
        }

        /* A wake that was deferred to this claim (a timeout, a signal, a
         * teardown) still stands for the sender, which waits for a reply now:
         * take it over here, in the window that drops the claim, and deliver it
         * below. Its wake stops a timeout armed above. Once the claim is
         * dropped a reply can end this wait and the sender start another before
         * the delivery, so the delivery to a thread names the wait seen here.
         */
        deferred = (thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) != 0;
        if (deferred) {
            ITF_CLR(thp, RTMUX_ITF_MSG_FORCE_RDY);
            deferred_status = (unsigned) KSTATUS(thp);
            if (TYPE_MASK(thp->type) != TYPE_VTHREAD) /* a soul has no count */
                deferred_seq = thread_wake_seq(thp);
        }
        notify_prio = (chp->flags & RTMUX_FLG_CHF_FIXED_PRIORITY)
                          ? 0
                          : msg_client_notify_prio(thp);
        END_SMP_XFER(act, thp);
        kspinlock_unlock(&chp->lock);

        /* By default the receiver runs with message driven priority. RUSH: Fix
         * for partition inheritance
         */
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

        /* Last: the wake can free the sender's connection and wait out the
         * grace period that keeps chp and thp allocated (fastmsg_end_claimed).
         */
        if (deferred && TYPE_MASK(thp->type) != TYPE_VTHREAD)
            (void) force_ready_wait(thp, deferred_status, deferred_seq);
        else if (deferred)
            (void) force_ready(thp, deferred_status);

        return ENOERROR;
    }

    /* No-one waiting for a msg — block on chp->receive_queue.
     *
     * Canonical WAIT_PENDING waiter pattern. Sequence:
     *
     *   1. early-exit checks (act->client cleanup, IMTO, PENDCAN)
     *   2. set WAIT_PENDING on act (bridge bit visible to wakers)
     *   3. under chp->lock: walk receive_queue, LINKPRIL_BEG act
     *   4. drop chp->lock
     *   5. unready(act, STATE_RECEIVE) — sets state, clears active,
     *      and (importantly) zeroes act->blocked_on inside block()
     *   6. restore act->blocked_on / args.ri after unready, since
     *      block() just zeroed it
     *   7. compiler barrier
     *   8. clear WAIT_PENDING — wakers spinning on the bit can now
     *      observe a fully-coherent (state, blocked_on, on-list)
     *      waiter
     *
     * Wakers (ksys_msg_sendv, force_ready STATE_RECEIVE / REPLY) spin on
     * RTMUX_ITF_WAIT_PENDING before pril_rem'ing the receiver, so they never
     * see act in a half-blocked state.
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

    /* Step 2: set WAIT_PENDING before LINKPRIL_BEG so concurrent wakers that
     * walk the queue spin until our unready completes.
     */
    ITF_SET(act, RTMUX_ITF_WAIT_PENDING);

    /* Step 3: receive_queue insertion under chp->lock. RECEIVENOTIFICATIONV
     * waiters go after non-notification-only ones so ksys_msg_sendv only needs
     * to inspect the head.
     *
     * The first probe dropped chp->lock before reaching here. In that window a
     * sender could have pushed onto chp->send_queue via ksys_msg_sendv's
     * pril_add. If we blindly pril_add act onto chp->receive_queue while a
     * sender is waiting, both threads end up blocked on opposite queues with
     * nobody to wake them — a lost wakeup. Re-probe send_queue under the lock;
     * if anything is there (sender thread, notification, or otherwise), drop
     * the lock and goto the top of the kernel extension to reuse the existing
     * claim/delivery path. act is still STATE_RUNNING (no unready yet), so the
     * restart is safe.
     */
    kspinlock_lock(&chp->lock);

    /* A channel destroy sets ->destroying under chp->lock before it drains
     * receive_queue. Linking act after that drain passed would leave it queued
     * on a channel that is about to be freed, with nobody left to wake it (the
     * drain loops, or a later teardown, then find a stale head). Mirror the
     * send paths' recheck.
     */
    if (chp->destroying) {
        kspinlock_unlock(&chp->lock);
        ITF_CLR(act, (RTMUX_ITF_WAIT_PENDING | RTMUX_ITF_RCVNOTIFICATION));
        return ESRCH;
    }
    {
        /* Match the first probe: ordinary senders cannot wake a
         * notification-only receive, and notification payload is not a claim.
         */
        thread_t *thp_recheck = receive_candidate(chp, notification_only);
        if (thp_recheck) {
            kspinlock_unlock(&chp->lock);

            /* Clear transition flags before retrying the first probe. */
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

    /* Step 5: unready (sched_slock-self-locking). block() inside zeroes
     * act->blocked_on; the WAIT_PENDING bridge covers the window where act is
     * on receive_queue with state==RUNNING.
     */
    unready(act, STATE_RECEIVE);

    /* End inheritance of partition and critical state. Must be after block() so
     * we micro-bill against the partition we were running in before resetting
     * to the original. PR26990.
     */
    act->dpp = act->orig_dpp;
    CRITICAL_CLEAR(act);

    /* Step 6: restore act->blocked_on / args.ri after unready (block NULL'd
     * blocked_on).
     */
    act->blocked_on = chp;
    IPC_BLK(act);
    act->args.ri.rmsg = kap->rmsg;
    act->args.ri.rparts = kap->rparts;
    act->args.ri.info = kap->info;

    /* Step 7+8: hardware SMP fence (rw,rw), then clear WAIT_PENDING. The fence
     * pairs with the waker's "cpu_smp_mb()" after its WAIT_PENDING spin —
     * without it, on a weakly-ordered SMP target (RISC-V is RVWMO), the sender
     * on another CPU could see the cleared WAIT_PENDING bit before the
     * preceding writes to blocked_on / args.ri / state become visible, and then
     * act on a partially-coherent receiver. A compiler barrier is not enough
     * here because the issue is hardware reordering, not just compiler
     * reordering.
     */
    cpu_smp_mb();
    ITF_CLR(act, RTMUX_ITF_WAIT_PENDING);

    /* Deliver a receive timeout that expired while arming. */
    timeout_deferred_fire();

    /* The receiver is published. A send that was claimed when the re-check
     * above stepped over it may have been given up since, while this receiver
     * was still WAIT_PENDING and so passed over by that release's match: match
     * now, under the lock that orders the two.
     */
    msg_channel_match(chp);

    /* Hardware fence AFTER the WAIT_PENDING clear to force the clear out of
     * this hart's store buffer before the kcall returns. The fence BEFORE the
     * clear ordered the preceding writes (state, blocked_on, args.ri) ahead of
     * the clear — but the clear itself could sit in this hart's store buffer
     * from the spec's point of view (RVWMO). A sender on another hart spinning
     * on WAIT_PENDING reads through cache coherence; without a sender-side
     * fence inside the spin, the spinner may keep seeing the pre-clear value
     * until the store drains.
     */
    cpu_smp_mb();
    return ENOERROR;
}


/* Reply to a client and unblock it (msg_replyv kcall).
 *
 * Validates the reply iovs, transfers the reply data to the reply-blocked
 * client thread named by kap->rcvid, then unlinks it from the reply queue and
 * readies it with the supplied status. The client is claimed via MSG_DELIVERY
 * so a concurrent error/force_ready cannot race the unlink. Parameters:
 *   act : the calling (active) thread (the server)
 *   kap : kcall args (rcvid, reply iov smsg/sparts, status)
 * Return value: EOK on success; an errno on fault/lookup failure.
 */
/* Caller holds chp->lock, having just unlinked a replied client. If that left
 * act with no client on the channel it serves, reset its pending-send loan to
 * the queue head here, under the lock, so a send queued meanwhile raises it
 * afterwards rather than being overwritten. Sets *changedp when it changed.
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

    /* Total and check an array of several entries first of all, in steps:
     * nothing is held yet, so a step that restarts the call has nothing to
     * undo. A bad array is acted on below, once the client is claimed and can
     * be failed with it.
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

    /* Claim thp with MSG_DELIVERY, under chp->lock, once it is known to be
     * reply-blocked on this connection and free of any other claim. From here,
     * with CONFIG_SMP_MSGOPT, force_ready on thp defers to this call
     * (dispatch.c's STATE_REPLY arm), so the unlinks at the success and error
     * tails cannot race a ConnectDetach or channel-destroy wake. Every path
     * that leaves before those tails must give the claim up with
     * msg_claim_release().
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

        /* The queue walk above is as long as the send queue. A restart leaves
         * the kernel, so it may not keep the claim: the restarted call takes it
         * again, and so may whoever runs in between.
         */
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

        /* Only a client that opted in (RTMUX_ITF_NATIVE_REPLY, set by the
         * client before its send, so ordered before this reply by the
         * rendezvous) gets its reply parsed as a native cap header. Any other
         * reply is opaque data: its bytes cannot name capabilities.
         */
        bool native_reply = (thp->internal_flags & RTMUX_ITF_NATIVE_REPLY) != 0;

        captx.hdr = NULL;
        captx.nxfers = 0;
        /* Reply IOVs */
        if (kap->sparts < 0) {
            /* Single part -- do the boundary check and copy if short message */
            uintptr_t base, last;
            int len;

            base = (uintptr_t) kap->smsg;
            len = (int) PARTS_TO_LEN(kap->sparts);
            last = base + (unsigned) len - 1;
            if ((base > last) ||
                !WITHIN_BOUNDARY(base, last, act->process->boundary_addr)) {
                /* We know length is non-zero from test above */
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
            /* Single iov_t -- do the boundary check and copy if short message
             */
            uintptr_t base, last, len;

            base = (uintptr_t) GETIOVBASE(kap->smsg);
            len = GETIOVLEN(kap->smsg);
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
            /* An array of several entries, totalled and checked on entry. */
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

        /* Up-front work is now done. There are a few things set:
         * - incoming reply IOVs are verified for boundary
         * - if short message, it has been copied into thp's short buffer
         * - flags is either zero (long message) or RTMUX_FLG_THR_BUFF_MSG if
         * short
         */

        /* This is a long message */
        if (flags == 0) {
            struct native_cap_status capst;

            act->args.ms.smsg = kap->smsg;
            act->args.ms.sparts = kap->sparts;
            START_SMP_XFER(act, thp);
            /* Yes. Transfer the data. */
            xferstat = fastmsg_xfer(thp, act);
            if (xferstat == XFER_RESTART) {
                /* thp is a reply-blocked client, not a queued endpoint: its
                 * claim goes back as a reply claim does, with nothing to match.
                 */
                END_SMP_XFER_SELF(act);
                msg_claim_release(chp, thp);
                return ENOERROR;
            }
            /* Keep thp's claim until the success tail unlinks it. */
            END_SMP_XFER_SELF(act);

#if CONFIG_PROCESSORS_MAX > 1 && defined(CONFIG_SMP_MSGOPT)
            if (thp->internal_flags & RTMUX_ITF_MSG_FORCE_RDY) {
                _TRACE_COMM_EMIT_REPLY(thp, cop, thp->tid + 1);

                /* it could be channel destroy: drop our claim and the flag
                 * together under chp->lock, then complete the abort, bound to
                 * the wait it was deferred from (msg_claim_release): once the
                 * claim is down another server can answer the client and the
                 * client block again before the wake.
                 */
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
            /* Short message. We only do something if there is no target as --
             * reply to proc case. Else, this is handled in specret.
             */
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

    /* msg_replyv's status is the value returned by the client's msg_send(). For
     * I/O replies that carry payload, I/O services conventionally return the
     * number of bytes produced. Do not let a stale or otherwise oversized
     * positive status report more bytes than the client made room for;
     * proc_read's combined lseek+read path uses that value to advance through
     * its destination buffer.
     */
    if (kap->status > 0 && kap->sparts != 0 && thp->args.ms.rparts != 0 &&
        (uint32_t) kap->status > thp->args.ms.dstmsglen) {
        kap->status = (int) thp->args.ms.dstmsglen;
    }

    /* LINKPRIL_REM under chp->lock; clear the MSG_DELIVERY claim INSIDE the
     * lock so a concurrent force_ready that wins the chp->lock race after our
     * release sees thp no longer on reply_queue and skips its own LINKPRIL_REM.
     */
    kspinlock_lock(&chp->lock);
    LINKPRIL_REM(thp);
    reply_pending_loan_locked(act, chp, changedp);

    /* Completed under the lock: a force_ready (ConnectDetach's EBADF sweep)
     * that wins the lock after our release sees blocked_on != cop and leaves
     * thp, and its link, alone. thp stays STATE_REPLY until ready() below.
     */
    if (thp->blocked_on == cop) {
        thp->blocked_on = NULL;
        IPC_BLK(thp);
    }

    /* The reply completes the exchange, so it supersedes an abort a channel
     * destroy deferred to us; drop that flag with the claim, in the same lock
     * window, so it cannot linger on a healthy client.
     */
    ITF_CLR(thp, RTMUX_ITF_MSG_DELIVERY | RTMUX_ITF_MSG_FORCE_RDY);
    kspinlock_unlock(&chp->lock);
    if (connect_links_drop(cop)) {
        connect_detach(cop, thp->priority);
    }

    /* Publish the reply status into thp's trap frame BEFORE making it runnable.
     * On SMP, ready(thp) can dispatch the client on another hart immediately;
     * if SETKSTATUS ran after, the client could return from MsgSend reading a
     * stale status, and SETKSTATUS would be writing the trap frame of a thread
     * already executing on another hart (live-context corruption).
     */
    SETKSTATUS(thp, (unsigned) kap->status);
    ready(thp);

    return EOK;

xfer_err:

    /* Fault -- determine if this is sender or replyer. If replier faulted let
     * him know and abort the operation and wakup the sender with an error.
     */
    status = EFAULT;
    msg_request_answered(act, thp, cop); /* the request ends here too */

    /* Same LINKPRIL_REM + claim/flag clear under chp->lock as the success path.
     */
    kspinlock_lock(&chp->lock);
    LINKPRIL_REM(thp);
    reply_pending_loan_locked(act, chp, changedp);
    /* Complete the exchange under the lock; see ksys_msg_replyv. */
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

/* Reply to a client with an error and unblock it (msg_error kcall).
 *
 * Wakes the reply-blocked client thread named by kap->rcvid with the supplied
 * errno (or restarts its kcall for ERESTART), unlinks it from the reply queue,
 * and detaches the connection if its last link goes away. The client is claimed
 * via MSG_DELIVERY to keep concurrent reply/force_ready paths off it.
 * Parameters:
 *   act : the calling (active) thread (the server)
 *   kap : kcall args (rcvid, err)
 * Return value: EOK on success; ESRCH if the rcvid no longer names a
 *               reply-blocked client.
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
    /* Same claim as ksys_msg_replyv. */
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

    /* LINKPRIL_REM + MSG_DELIVERY claim clear under chp->lock. Same atomicity
     * discipline as ksys_msg_replyv / ksys_msg_sendv: the claim that gated
     * other wakers off this thread is released INSIDE the chp->lock window,
     * after LINKPRIL_REM completes, so any concurrent path that wakes up
     * immediately after our release sees thp no longer on the queue and skips
     * its own LINKPRIL_REM.
     */
    kspinlock_lock(&chp->lock);
    LINKPRIL_REM(thp);
    reply_pending_loan_locked(act, chp, changedp);

    /* Complete the exchange under the lock; see ksys_msg_replyv. The error
     * supersedes a deferred abort as a reply does: a MSG_FORCE_RDY left on the
     * readied client would make a later force_ready ready it twice.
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

    /* A deferred wake could write the client's status until the unlink. Publish
     * the winning error, or restore the original call arguments, now.
     */
    if (destroy) {
        if (kap->err != EOK && kap->err != ERESTART)
            LOGF_W("remote channel_destroy failed %d\n", kap->err);
        KCALL_RESTART(thp);
    } else if (kap->err == ERESTART) {
        /* A fresh send must rescan the vectors. Only the deadline carries over,
         * not the transfer cursor used by an in-kernel preemption.
         */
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

/* A server's request loan ends when it has no client left: it replied to (or
 * errored) the client that lent it, or that client already left by timeout,
 * signal or teardown (the reply then fails, but the loan is just as stale).
 * `pend_changed` says the body reset the pending-send loan under chp->lock
 * (reply_pending_loan_locked). A notification loan stays until the next
 * receive, and replying to an older client while serving a newer one keeps the
 * newer client's loan.
 *
 * Dropping a loan can switch act out right here, and the trap path writes a
 * returned status only while act is still running, so publish the status first
 * and return ENOERROR.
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
