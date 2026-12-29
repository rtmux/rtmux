/*
 * lkl-netd - gated LKL network personality prototype.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include <align.h>

struct netd_ocb;
#define IOSERV_OCB_T struct netd_ocb
#define IOSERV_HANDLE_T void

#include <devctl/common.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/iomsg.h>
#include <sys/ioserv.h>
#include <sys/poll.h>
#include <sys/rtmux-core.h>
#include <sys/stat.h>
#include <sys/virtio-mmio-msg.h>
#include <sys/wait.h>
#include <unistd.h>

#include <lkl.h>
#include <lkl_host.h>
#include <lkl/asm-generic/errno.h>
#include <lkl/asm-generic/poll.h>
#include <lkl/asm-generic/socket.h>
#include <lkl/linux/icmp.h>
#include <lkl/linux/in.h>
#include <lkl/linux/time.h>

#include "domain.h"
#include "prio.h"
#include "server.h"
#include "virtio.h"
#include <ioserv-reply.h>

#define NETD_SLOTS 4

/* Linux MSG_DONTWAIT, which the LKL user headers do not carry: a data socket
 * stays blocking for connect(), and each read or write asks not to wait.
 */
#define NETD_MSG_DONTWAIT 0x40

/* The largest UDP datagram a data file reads or writes whole: the IPv4 payload
 * limit. A larger write fails EMSGSIZE without sending.
 */
#define NETD_DGRAM_MAX 65507

/* A blocking stream write past the receive buffer is carried in pieces of this
 * many bytes, read from the client as the previous piece is sent.
 */
#define NETD_PIECE 16384

extern char **environ;

static const char *const exports[] = {
    [0] = "/net/ipifc",     [1] = "/net/route", [2] = "/net/dns",
    [3] = "/net/ping",      [4] = "/net/stats", [5] = "/net/tcp/clone",
    [6] = "/net/udp/clone",
};

enum netd_kind {
    NETD_DIR,
    NETD_TEXT,
    NETD_TCP_CLONE,
    NETD_TCP_CTL,
    NETD_TCP_DATA,
    NETD_UDP_CLONE,
    NETD_UDP_CTL,
    NETD_UDP_DATA,
    NETD_DNS,
    NETD_PING,
};

struct netd_ocb {
    enum netd_kind kind;
    int slot;
    pid_t owner; /* data OCBs: the slot owner when this was opened */
    unsigned ioflag;
    char text[1024];
    size_t len;
    off_t pos;
    char path[16];
};

static int tcp_fd[NETD_SLOTS] = {
    [0] = -1,
    [1] = -1,
    [2] = -1,
    [3] = -1,
};
static int udp_fd[NETD_SLOTS] = {
    [0] = -1,
    [1] = -1,
    [2] = -1,
    [3] = -1,
};
static pid_t tcp_owner[NETD_SLOTS];
static pid_t udp_owner[NETD_SLOTS];
static unsigned dns_addr[5] = {
    [0] = 10, [1] = 0, [2] = 2, [3] = 3, [4] = 53,
};
static bool crash_on_ping;
static dispatch_t *netd_dpp;
static int netd_path_id = -1;

/* A blocking read or write of a data socket that found it not ready: the client
 * is left reply-blocked and the entry waits on its slot until the watcher sees
 * the socket ready and the parker finishes it, so no request holds the
 * admission lock while a socket is quiet. A read keeps its length and uses data
 * as its buffer; a write keeps the bytes still to send in data[off..len) and
 * the count already sent before them in base. A stream write carried in pieces
 * (NETD_PIECE) also has more bytes still in the client's message, from offset
 * from on, read into data a piece at a time once the one before is sent. ocb is
 * the open the request came on, and scoid and coid the client connection, used
 * only to fail its entries when that open or that descriptor closes.
 */
struct netd_park {
    struct netd_park *next;
    const struct netd_ocb *ocb;
    int scoid;
    int coid;
    int rcvid;
    int prio;    /* the client's, which it holds the domain's floor at */
    int dir;     /* NETD_PARK_RD or NETD_PARK_WR */
    int err;     /* the answer, once finished and waiting to be sent */
    bool cancel; /* unblock asked (netd_watch_lock): the parker answers EINTR */
    size_t len;
    size_t off;
    size_t base;
    size_t more; /* a write's bytes still in the client's message */
    size_t from; /* where they start there, for msg_read */
    char data[];
};

#define NETD_PARK_RD 0
#define NETD_PARK_WR 1

/* Readiness notifications (_IO_NOTIFY) for the data sockets, one set of lists
 * per slot. The watcher thread polls the LKL sockets that have a poller armed
 * and wakes it once the socket is ready. A poll with no events arms the OBAND
 * list, which a hangup or error wakes alone. fd is the LKL socket the arms were
 * made against, or -1, and gen counts the changes of the slot's socket: LKL
 * hands a closed socket's number to the next one, so the number cannot tell the
 * watcher that what it polled is still what is armed. set is what the watcher's
 * poll holds for the socket now, as NETD_WATCH_* bits. All are guarded by
 * netd_watch_lock: the slot tables are owned by the dispatch threads, so the
 * watcher's poll never reads them; the parker thread reads a slot's socket with
 * the admission lock held, as the dispatch threads do.
 */
struct netd_watch {
    int fd;
    unsigned gen;
    unsigned set;
    pthread_mutex_t
        pin; /* PI donation from a writer to the last notify check */
    ioserv_notify_t lists[IOSERV_NOTIFY_COUNT];

    /* The parked reads and writes, oldest first: changed with the admission
     * lock held and netd_watch_lock taken too, so the watcher may look at the
     * heads under netd_watch_lock alone.
     */
    struct netd_park *park[2];
    bool serve; /* handed to the parker; the watcher leaves it out till then */
};

#define NETD_WATCH_IN 0x1
#define NETD_WATCH_OUT 0x2
#define NETD_WATCH_HUP 0x4 /* hangup or error alone */

/* fd is set to -1 in serve_net before any request is served. */
static struct netd_watch tcp_watch[NETD_SLOTS];
static struct netd_watch udp_watch[NETD_SLOTS];

/* Inherits priority (made again at the start of main): the watcher and the
 * parker, at the domain's floor, take it after dispatch threads of any
 * priority. Taken through rtmux_lkl_lock (prio.h).
 */
static pthread_mutex_t netd_watch_lock = PTHREAD_MUTEX_INITIALIZER;

/* The NETD_WATCH_* bits of a mask of ioserv lists. */
static unsigned netd_list_bits(unsigned lists)
{
    return (lists & (1u << IOSERV_NOTIFY_INPUT) ? NETD_WATCH_IN : 0) |
           (lists & (1u << IOSERV_NOTIFY_OUTPUT) ? NETD_WATCH_OUT : 0) |
           (lists & (1u << IOSERV_NOTIFY_OBAND) ? NETD_WATCH_HUP : 0);
}

/* A poll arm holds the domain's floor (prio.c) at its client's priority until
 * it fires or goes, as that client's wakeup waits on the watcher and LKL's
 * threads as a parked request's answer does. One made by a part of a combined
 * message has no rcvid (0) to be disarmed by, so it holds nothing. ioserv calls
 * it with netd_watch_lock held.
 */
static void netd_arm_hold(const ioserv_notify_event_t *event, int held)
{
    if (event->rcvid == 0)
        return;
    if (held)
        rtmux_lkl_prio_hold(event->prio);
    else
        rtmux_lkl_prio_drop(event->prio);
}
static pthread_cond_t netd_watch_cond = PTHREAD_COND_INITIALIZER;

/* The parker thread finishes the parked requests of the slots the watcher saw
 * ready (serve set), under the admission lock: the watcher itself never waits
 * for that lock, so a long request cannot hold up the pollers' wakeups.
 */
static pthread_cond_t netd_park_cond = PTHREAD_COND_INITIALIZER;
static bool netd_park_pending;

/* An LKL eventfd in the watcher's poll set: an arm that adds to what the
 * watcher polls (a socket, or a condition of one) writes it, so the watcher
 * takes it into its set at once. -1 when LKL has no eventfd; the watcher then
 * looks for new arms every NETD_WATCH_MS.
 */
static int netd_watch_kick = -1;

/* Have the watcher take its poll set again now. */
static void netd_kick(void)
{
    uint64_t one = 1;

    if (netd_watch_kick >= 0)
        (void) lkl_sys_write((unsigned int) netd_watch_kick, (char *) &one,
                             sizeof one);
}

/* Armed notifications, and the kicks they needed, as /net/stats shows them. */
static unsigned long long netd_poll_arms;
static unsigned long long netd_poll_kicks;

static unsigned long long netd_poll_count(const unsigned long long *counter)
{
    unsigned long long n;

    rtmux_lkl_lock(&netd_watch_lock);
    n = *counter;
    pthread_mutex_unlock(&netd_watch_lock);
    return n;
}

/* How often a notify checks a slot again that changed under it; the last check
 * is made with the slot pinned, so it cannot be overtaken. The --notify-retries
 * flag sets it, to 0 to run every arm that way (the lkl-netd-poll-spent mode).
 */
#define NETD_NOTIFY_RETRIES 4
static unsigned netd_notify_retries = NETD_NOTIFY_RETRIES;

/* The counters of /net/stats before and after the ioserv block, one line each:
 * the name shown and its value. The text, its arguments and its longest size
 * all come from these lists; stats is the host statistics snapshot.
 */
#define NETD_STATS_BEFORE(X)                          \
    X(poll_arms, netd_poll_count(&netd_poll_arms))    \
    X(poll_kicks, netd_poll_count(&netd_poll_kicks))  \
    X(page_current, stats.page_current)               \
    X(page_high, stats.page_high)                     \
    X(page_total, stats.page_total)                   \
    X(dma_current, stats.dma_current)                 \
    X(dma_high, stats.dma_high)                       \
    X(dma_total, stats.dma_total)                     \
    X(net_bounce_rx_bytes, stats.net_bounce_rx_bytes) \
    X(net_bounce_tx_bytes, stats.net_bounce_tx_bytes)
#define NETD_STATS_AFTER(X)                               \
    X(lkl_block_read_bytes, stats.lkl_block_read_bytes)   \
    X(lkl_block_write_bytes, stats.lkl_block_write_bytes) \
    X(lkl_threads, stats.thread_count)                    \
    X(lkl_thread_stack_bytes, stats.thread_stack_bytes)   \
    X(prio_floor_high, prio.high)                         \
    X(prio_floor_moves, prio.moves)                       \
    X(prio_set_failures, prio.set_failures)
#define NETD_STATS_LINE(name, value) #name " %llu\n"
#define NETD_STATS_ARG(name, value) , (unsigned long long) (value)
#define NETD_STATS_ONE(name, value) +1
#define NETD_STATS_FMT                                               \
    "server lkl-netd\nnetwork ipv4\nlkl_mem %s\n" NETD_STATS_BEFORE( \
        NETD_STATS_LINE) "%s" NETD_STATS_AFTER(NETD_STATS_LINE)
#define NETD_WATCH_MS 20
#define NETD_WATCH_IDLE_MS 1000

struct lkl_linger0 {
    int l_onoff;
    int l_linger;
};

static int start_lkl_stack(void)
{
    return rtmux_lkl_start_kernel("lkl-netd", "Linux TCP/IP stack",
                                  RTMUX_LKL_NETD_CMDLINE);
}

static uint16_t be16(uint16_t v)
{
    return (uint16_t) ((v << 8) | (v >> 8));
}

static unsigned ipv4(unsigned a, unsigned b, unsigned c, unsigned d)
{
    unsigned char bytes[4];
    unsigned out;

    bytes[0] = (unsigned char) a;
    bytes[1] = (unsigned char) b;
    bytes[2] = (unsigned char) c;
    bytes[3] = (unsigned char) d;
    memcpy(&out, bytes, sizeof(out));
    return out;
}

static uint16_t inet_cksum(const void *data, size_t len)
{
    const unsigned char *p = data;
    unsigned sum = 0;

    while (len > 1) {
        sum += ((unsigned) p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len != 0)
        sum += (unsigned) p[0] << 8;
    while ((sum >> 16) != 0)
        sum = (sum & 0xffffU) + (sum >> 16);
    return (uint16_t) ~sum;
}

static int configure_net(int id)
{
    int ifindex;
    int ret;

    rtmux_lkl_status("lkl-netd: query ifindex\n");
    ifindex = lkl_netdev_get_ifindex(id);
    if (ifindex < 0) {
        fprintf(stderr, "lkl-netd: lkl_netdev_get_ifindex: %s\n",
                lkl_strerror(ifindex));
        return ifindex;
    }
    fprintf(stderr, "lkl-netd: ifindex=%d\n", ifindex);
    rtmux_lkl_status("lkl-netd: if addr\n");
    ret = lkl_if_set_ipv4(ifindex, ipv4(10, 0, 2, 15), 24);
    if (ret < 0) {
        fprintf(stderr, "lkl-netd: lkl_if_set_ipv4: %s\n", lkl_strerror(ret));
        return ret;
    }
    rtmux_lkl_status("lkl-netd: if up\n");
    ret = lkl_if_up(ifindex);
    if (ret < 0) {
        fprintf(stderr, "lkl-netd: lkl_if_up: %s\n", lkl_strerror(ret));
        return ret;
    }
    rtmux_lkl_status("lkl-netd: route\n");
    ret = lkl_set_ipv4_gateway(ipv4(10, 0, 2, 2));
    if (ret < 0) {
        fprintf(stderr, "lkl-netd: lkl_set_ipv4_gateway: %s\n",
                lkl_strerror(ret));
        return ret;
    }
    rtmux_lkl_status("lkl-netd: if0 10.0.2.15/24 gw 10.0.2.2\n");
    return 0;
}

static void crash_after_start(void)
{
    volatile int *p = (volatile int *) 0;

    rtmux_lkl_status("lkl-netd: intentional crash after start\n");
    *p = 1;
}

static struct netd_watch *watch_for(const int *slots, int slot)
{
    return &(slots == tcp_fd ? tcp_watch : udp_watch)[slot];
}

/* The watch of a data OCB's slot. */
static struct netd_watch *ocb_watch(const struct netd_ocb *ocb)
{
    return watch_for(ocb->kind == NETD_TCP_DATA ? tcp_fd : udp_fd, ocb->slot);
}

/* Whether the client of rcvid asked to be unblocked, by a signal or a timeout,
 * or is gone.
 */
static bool netd_unblock_asked(int rcvid)
{
    struct _msg_info info;

    return msg_info(rcvid, &info) == -1 ||
           (info.flags & RTMUX_MI_UNBLOCK_REQ) != 0;
}

/* Answer a parked request and free it: err, or for a read the bytes in data and
 * for a write the bytes sent. A write that sent some bytes before err reports
 * them instead, as write() does.
 */
static void park_finish(struct netd_park *p, int err)
{
    if (p->dir == NETD_PARK_WR && p->base + p->off > 0)
        err = EOK;
    if (err != EOK)
        (void) msg_error(p->rcvid, err);
    else if (p->dir == NETD_PARK_RD)
        (void) msg_reply(p->rcvid, (int) p->len, p->data, (int) p->len);
    else
        (void) msg_reply(p->rcvid, (int) (p->base + p->off), NULL, 0);
    rtmux_lkl_prio_drop(p->prio);
    free(p);
}

/* Parked requests failed because their slot or descriptor is gone, to be
 * answered by netd_unlock once the admission lock is released, as park_done's
 * are. Under the admission lock.
 */
static struct netd_park *netd_park_failed;

/* Fail with err the entries on *list that came on ocb, and with info non-NULL
 * on that client connection, or all with ocb NULL. Called with the admission
 * lock and netd_watch_lock held. They go to netd_park_failed.
 */
static void park_fail_list(struct netd_park **list,
                           const struct netd_ocb *ocb,
                           const struct _msg_info *info,
                           int err)
{
    while (*list) {
        struct netd_park *p = *list;

        if ((ocb && p->ocb != ocb) ||
            (info && (p->scoid != info->scoid || p->coid != info->coid))) {
            list = &p->next;
            continue;
        }
        *list = p->next;
        p->err = err;
        p->next = netd_park_failed;
        netd_park_failed = p;
    }
}

static void park_answer(struct netd_park *done);

/* Release the admission lock, then answer the requests park_fail failed under
 * it: a client answered with the lock still held would find it busy (EAGAIN) on
 * its next request. Every release in this server goes through here.
 */
static int netd_unlock(ioserv_context_t *ctp, void *msg, void *ocb)
{
    struct netd_park *failed = netd_park_failed;
    int ret;

    netd_park_failed = NULL;
    ret = rtmux_lkl_admission_unlock(ctp, msg, ocb);
    park_answer(failed);
    return ret;
}

static void park_fail(struct netd_watch *w,
                      const struct netd_ocb *ocb,
                      const struct _msg_info *info,
                      int err)
{
    park_fail_list(&w->park[NETD_PARK_RD], ocb, info, err);
    park_fail_list(&w->park[NETD_PARK_WR], ocb, info, err);
}

/* Every write to a slot table goes through here. The notify handler reads the
 * tables without the admission lock, under netd_watch_lock, so the writers take
 * it too. A socket that leaves the slot wakes its pollers, so they look again
 * and find it gone. owners is NULL to leave the owner as it is.
 */
static void slot_store(int *slots, pid_t *owners, int slot, int fd, pid_t owner)
{
    struct netd_watch *w = watch_for(slots, slot);

    rtmux_lkl_lock(&w->pin);
    rtmux_lkl_lock(&netd_watch_lock);
    slots[slot] = fd;
    if (owners)
        owners[slot] = owner;
    w->gen++;
    w->set = 0; /* what the watcher polls is the old socket */
    if (w->fd >= 0) {
        w->fd = -1;
        for (int i = 0; i < IOSERV_NOTIFY_COUNT; i++)
            ioserv_notify_trigger(w->lists, INT_MAX, i);
    }
    park_fail(w, NULL, NULL, ENOTCONN);
    pthread_mutex_unlock(&netd_watch_lock);
    pthread_mutex_unlock(&w->pin);
}

/* Close a slot's socket. A TCP close ends the stream as close() does on Linux:
 * with linger off it returns at once and LKL's stack goes on sending what was
 * queued, then a FIN, bounded by its own retransmission and FIN timeouts (bytes
 * received but never read make it a reset, as on Linux).
 */
static void slot_close(int *slots, pid_t *owners, int slot)
{
    int fd;

    if (slot < 0 || slot >= NETD_SLOTS)
        return;
    fd = slots[slot];
    slot_store(slots, owners, slot, -1, 0);
    if (fd >= 0) {
        lkl_sys_close((unsigned int) fd);

        /* A watcher parked in poll() on fd holds the file until it returns, so
         * the close (and its FIN or reset) waits for it: wake it now.
         */
        netd_kick();
    }
}

/* Make the next close of fd a reset that drops what was queued. */
static void socket_abort(int fd)
{
    struct lkl_linger0 linger = {.l_onoff = 1, .l_linger = 0};

    (void) lkl_sys_setsockopt(fd, LKL_SOL_SOCKET, LKL_SO_LINGER,
                              (char *) &linger, sizeof(linger));
}

static int owner_live(pid_t pid)
{
    return pid > 0 && kill(pid, 0) == EOK;
}

static int slot_alloc(int *slots, pid_t *owners, pid_t owner)
{
    for (int i = 0; i < NETD_SLOTS; i++) {
        if (slots[i] != -1 && owners[i] != 0 && !owner_live(owners[i])) {
            if (slots[i] >= 0) /* nobody reads the rest: reset the stream */
                socket_abort(slots[i]);
            slot_close(slots, owners, i);
        }
        if (slots[i] == -1) {
            slot_store(slots, owners, i, -2, owner);
            return i;
        }
    }
    return -1;
}

/* Ownership is by raw pid; orphaned slots are reclaimed lazily in slot_alloc()
 * (and eagerly via close_ocb when the owner dies holding the data OCB).
 * Deliberately no liveness probe on this hot path, since it would let any
 * caller force a /proc syscall storm on the single dispatch thread without even
 * closing the pid-recycling window (a recycled pid equals the owner). Upgrade
 * path: hand out a non-guessable slot handle from clone instead of a 0..N
 * index.
 */
static int slot_check(const int *slots,
                      const pid_t *owners,
                      int slot,
                      pid_t pid)
{
    if (slot < 0 || slot >= NETD_SLOTS)
        return EINVAL;
    if (owners[slot] == 0 && slots[slot] == -1)
        return ENOENT;
    if (owners[slot] != pid)
        return EACCES;
    return EOK;
}

static int socket_connect(int type,
                          int *slots,
                          int slot,
                          unsigned a,
                          unsigned b,
                          unsigned c,
                          unsigned d,
                          unsigned port)
{
    struct lkl_sockaddr_in addr;
    long fd;
    long ret;

    if (slot < 0 || slot >= NETD_SLOTS || port > 65535)
        return EINVAL;
    fd = slots[slot];
    slot_store(slots, NULL, slot, -2, 0);
    if (fd >= 0) {
        lkl_sys_close((unsigned int) fd);
        netd_kick(); /* as in slot_close */
    }
    fd = lkl_sys_socket(LKL_AF_INET, type, 0);
    if (fd < 0) {
        slot_store(slots, NULL, slot, -1, 0);
        return lkl_errno(fd);
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = LKL_AF_INET;
    addr.sin_port = be16((uint16_t) port);
    addr.sin_addr.lkl_s_addr = ipv4(a, b, c, d);
    ret =
        lkl_sys_connect((int) fd, (struct lkl_sockaddr *) &addr, sizeof(addr));
    if (ret < 0)
        goto fail;
    slot_store(slots, NULL, slot, (int) fd, 0);
    return EOK;

fail:
    lkl_sys_close((unsigned int) fd);
    slot_store(slots, NULL, slot, -1, 0);
    return lkl_errno(ret);
}

static int tcp_connect(unsigned a,
                       unsigned b,
                       unsigned c,
                       unsigned d,
                       unsigned port,
                       int slot)
{
    return socket_connect(LKL_SOCK_STREAM, tcp_fd, slot, a, b, c, d, port);
}

static int udp_connect(unsigned a,
                       unsigned b,
                       unsigned c,
                       unsigned d,
                       unsigned port,
                       int slot)
{
    return socket_connect(LKL_SOCK_DGRAM, udp_fd, slot, a, b, c, d, port);
}

/* Whether p is at the end of a control line: only a line ending may follow. */
static int at_line_end(const char *p)
{
    while (*p == '\n' || *p == '\r')
        p++;
    return *p == '\0';
}

static int parse_connect(const char *cmd, unsigned out[5])
{
    const char *p = cmd;
    char *end;

    if (strncmp(p, "connect ", 8) != 0)
        return -1;
    p += 8;
    for (int i = 0; i < 5; i++) {
        unsigned long v;

        errno = 0;
        v = strtoul(p, &end, 10);
        if (errno != 0 || end == p || v > (i == 4 ? 65535UL : 255UL))
            return -1;
        out[i] = (unsigned) v;
        if (i < 3) {
            if (*end != '.')
                return -1;
            p = end + 1;
        } else if (i == 3) {
            if (*end != ' ')
                return -1;
            p = end + 1;
        } else if (!at_line_end(end)) {
            return -1;
        }
    }
    return 0;
}

static int parse_nameserver(const char *cmd, unsigned out[5])
{
    const char *p = cmd;
    char *end;

    if (strncmp(p, "nameserver ", 11) == 0)
        p += 11;
    for (int i = 0; i < 5; i++) {
        unsigned long v;

        if (i == 4 && (*p == '\0' || *p == '\n' || *p == '\r')) {
            out[i] = 53;
            break;
        }
        errno = 0;
        v = strtoul(p, &end, 10);
        if (errno != 0 || end == p || v > (i == 4 ? 65535UL : 255UL))
            return -1;
        out[i] = (unsigned) v;
        if (i < 3) {
            if (*end != '.')
                return -1;
            p = end + 1;
        } else if (i == 3) {
            if (*end == '\0' || *end == '\n' || *end == '\r') {
                out[4] = 53;
                break;
            }
            if (*end != ' ')
                return -1;
            p = end + 1;
        } else if (!at_line_end(end)) {
            return -1;
        }
    }
    return 0;
}

static int parse_ping_line(const char *cmd, unsigned out[4], unsigned *timeout)
{
    const char *p = cmd;
    char *end;

    for (int i = 0; i < 4; i++) {
        unsigned long v;

        errno = 0;
        v = strtoul(p, &end, 10);
        if (errno != 0 || end == p || v > 255UL)
            return -1;
        out[i] = (unsigned) v;
        if (i < 3) {
            if (*end != '.')
                return -1;
            p = end + 1;
        } else {
            p = end;
        }
    }
    while (*p == ' ' || *p == '\t')
        p++;
    *timeout = 3;
    if (*p != '\0' && *p != '\n' && *p != '\r') {
        unsigned long v;

        errno = 0;
        v = strtoul(p, &end, 10);
        if (errno != 0 || end == p || v == 0 || v > 30UL)
            return -1;
        *timeout = (unsigned) v;
        p = end;
    }
    return at_line_end(p) ? 0 : -1;
}

static int icmp_ping(unsigned a,
                     unsigned b,
                     unsigned c,
                     unsigned d,
                     unsigned timeout,
                     char *out,
                     size_t outsz)
{
    struct lkl_sockaddr_in addr;
    struct lkl_pollfd pfd;
    struct lkl_timeval tv;
    unsigned char pkt[sizeof(struct lkl_icmphdr) + 56];
    unsigned char rx[128];
    struct lkl_icmphdr *icmp = (struct lkl_icmphdr *) (void *) pkt;
    long fd;
    long ret;
    size_t off;
    unsigned ttl = 64;

    fd = lkl_sys_socket(LKL_AF_INET, LKL_SOCK_RAW, LKL_IPPROTO_ICMP);
    if (fd < 0)
        return (int) fd;
    tv.tv_sec = (long) timeout;
    tv.tv_usec = 0;
    ret = lkl_sys_setsockopt((int) fd, LKL_SOL_SOCKET, LKL_SO_RCVTIMEO,
                             (char *) &tv, sizeof(tv));
    if (ret < 0) {
        lkl_sys_close((unsigned int) fd);
        return (int) ret;
    }
    memset(pkt, 0, sizeof(pkt));
    icmp->type = LKL_ICMP_ECHO;
    icmp->un.echo.id = be16(0x5254);
    icmp->un.echo.sequence = be16(1);
    memset(pkt + sizeof(*icmp), 0xa5, sizeof(pkt) - sizeof(*icmp));
    icmp->checksum = be16(inet_cksum(pkt, sizeof(pkt)));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = LKL_AF_INET;
    addr.sin_addr.lkl_s_addr = ipv4(a, b, c, d);
    ret = lkl_sys_sendto((int) fd, pkt, sizeof(pkt), 0,
                         (struct lkl_sockaddr *) &addr, sizeof(addr));
    if (ret < 0) {
        lkl_sys_close((unsigned int) fd);
        return (int) ret;
    }
    pfd.fd = (int) fd;
    pfd.events = LKL_POLLIN;
    pfd.revents = 0;
    ret = lkl_sys_poll(&pfd, 1, (int) timeout * 1000);
    if (ret <= 0) {
        lkl_sys_close((unsigned int) fd);
        return ret == 0 ? -LKL_EIO : (int) ret;
    }
    if ((pfd.revents & LKL_POLLIN) == 0) {
        lkl_sys_close((unsigned int) fd);
        return -LKL_EIO;
    }
    ret = lkl_sys_recvfrom((int) fd, rx, sizeof(rx), 0, NULL, NULL);
    lkl_sys_close((unsigned int) fd);
    if (ret < 0)
        return (int) ret;

    off = 0;
    if (ret >= 20 && (rx[0] >> 4) == 4) {
        ttl = rx[8];
        off = (size_t) (rx[0] & 0x0fU) * 4U;
    }
    if (off + sizeof(struct lkl_icmphdr) > (size_t) ret)
        return -LKL_EPROTO;
    icmp = (struct lkl_icmphdr *) (void *) (rx + off);
    if (icmp->type != LKL_ICMP_ECHOREPLY || icmp->un.echo.id != be16(0x5254) ||
        icmp->un.echo.sequence != be16(1))
        return -LKL_EPROTO;
    snprintf(out, outsz, "%ld %u %u.%u.%u.%u\n", ret - (long) off, ttl, a, b, c,
             d);
    return 0;
}

static int parse_slot_path(const char *path,
                           const char *proto,
                           const char *leaf,
                           int *slot)
{
    const char *p = path;
    char *end;
    unsigned long v;

    if (strncmp(p, proto, strlen(proto)) != 0)
        return 0;
    p += strlen(proto);
    if (*p++ != '/')
        return 0;
    errno = 0;
    v = strtoul(p, &end, 10);
    if (errno != 0 || end == p || v >= NETD_SLOTS || *end++ != '/')
        return 0;
    if (strcmp(end, leaf) != 0)
        return 0;
    *slot = (int) v;
    return 1;
}

static int netd_readdir(ioserv_context_t *ctp,
                        io_read_t *msg,
                        struct netd_ocb *ocb)
{
    static const char *const names[] = {
        [0] = "dns",   [1] = "ipifc", [2] = "ping", [3] = "route",
        [4] = "stats", [5] = "tcp",   [6] = "udp",
    };
    struct dirent *dp = (struct dirent *) (void *) msg;
    size_t max_bytes;
    size_t used = 0;

    max_bytes = msg->i.nbytes;
    if (max_bytes > ioserv_msg_room(ctp))
        max_bytes = ioserv_msg_room(ctp);
    while (ocb->pos < (off_t) (sizeof(names) / sizeof(names[0]))) {
        const char *name = names[ocb->pos];

        if (ioserv_dirent_add(dp, max_bytes, &used, (ino_t) (ocb->pos + 1),
                              ocb->pos + 1, name, strlen(name)) < 0) {
            if (used == 0)
                return EINVAL;
            break;
        }
        ocb->pos++;
    }
    _IO_SET_READ_NBYTES(ctp, used);
    return used > 0 ? IOSERV_PTR(ctp, dp, used) : EOK;
}

static int netd_open(ioserv_context_t *ctp,
                     io_open_t *msg,
                     void *handle,
                     void *extra)
{
    struct netd_ocb *ocb;
    int slot = -1;
    int ret;

    (void) handle;
    (void) extra;
    if (!rtmux_lkl_connect_path_ok((size_t) ctp->size, &msg->connect))
        return EINVAL;
    ret = rtmux_lkl_admission_lock(ctp, msg, NULL);
    if (ret != EOK)
        return ret;
    ocb = calloc(1, sizeof(*ocb));
    if (!ocb) {
        netd_unlock(ctp, msg, NULL);
        return ENOMEM;
    }
    ocb->ioflag = msg->connect.ioflag;
    if (msg->connect.path[0] == '\0' || !strcmp(msg->connect.path, "tcp") ||
        !strcmp(msg->connect.path, "udp")) {
        ocb->kind = NETD_DIR;
        (void) snprintf(ocb->path, sizeof ocb->path, "/net%s%s",
                        msg->connect.path[0] ? "/" : "", msg->connect.path);
    } else if (!strcmp(msg->connect.path, "tcp/clone")) {
        /* clone exists to be read for the slot id; a write-only open can't do
         * that, so don't let it tie up one of NETD_SLOTS slots. A live client
         * can still leak slots by opening clone (each reserves a slot) without
         * ever writing "close" to the ctl node. Only 4 slots exist; they're
         * reclaimed when the owner dies (close_ocb / slot_alloc's dead-owner
         * sweep) but not while it lives. Upgrade path if this matters: refcount
         * connections with an idle timeout, or free the slot when the clone fd
         * closes unconnected (needs the client to hold clone open like Plan9
         * ctl, which net_clone_id currently doesn't).
         */
        if (!(msg->connect.ioflag & _IO_FLAG_RD)) {
            free(ocb);
            netd_unlock(ctp, msg, NULL);
            return EBADF;
        }
        slot = slot_alloc(tcp_fd, tcp_owner, ctp->info.pid);
        if (slot < 0) {
            free(ocb);
            netd_unlock(ctp, msg, NULL);
            return EBUSY;
        }
        ocb->kind = NETD_TCP_CLONE;
        ocb->slot = slot;
        ocb->len =
            rtmux_lkl_text_format(ocb->text, sizeof(ocb->text), "%d\n", slot);
    } else if (parse_slot_path(msg->connect.path, "tcp", "ctl", &slot)) {
        int ret = slot_check(tcp_fd, tcp_owner, slot, ctp->info.pid);

        if (ret != EOK) {
            free(ocb);
            netd_unlock(ctp, msg, NULL);
            return ret;
        }
        ocb->kind = NETD_TCP_CTL;
        ocb->slot = slot;
        ocb->len =
            rtmux_lkl_text_format(ocb->text, sizeof(ocb->text), "closed\n");
    } else if (parse_slot_path(msg->connect.path, "tcp", "data", &slot)) {
        int ret = slot_check(tcp_fd, tcp_owner, slot, ctp->info.pid);

        if (ret != EOK) {
            free(ocb);
            netd_unlock(ctp, msg, NULL);
            return ret;
        }
        ocb->kind = NETD_TCP_DATA;
        ocb->slot = slot;
        ocb->owner = ctp->info.pid;
    } else if (!strcmp(msg->connect.path, "udp/clone")) {
        if (!(msg->connect.ioflag & _IO_FLAG_RD)) {
            free(ocb);
            netd_unlock(ctp, msg, NULL);
            return EBADF;
        }
        slot = slot_alloc(udp_fd, udp_owner, ctp->info.pid);
        if (slot < 0) {
            free(ocb);
            netd_unlock(ctp, msg, NULL);
            return EBUSY;
        }
        ocb->kind = NETD_UDP_CLONE;
        ocb->slot = slot;
        ocb->len =
            rtmux_lkl_text_format(ocb->text, sizeof(ocb->text), "%d\n", slot);
    } else if (parse_slot_path(msg->connect.path, "udp", "ctl", &slot)) {
        int ret = slot_check(udp_fd, udp_owner, slot, ctp->info.pid);

        if (ret != EOK) {
            free(ocb);
            netd_unlock(ctp, msg, NULL);
            return ret;
        }
        ocb->kind = NETD_UDP_CTL;
        ocb->slot = slot;
        ocb->len =
            rtmux_lkl_text_format(ocb->text, sizeof(ocb->text), "closed\n");
    } else if (parse_slot_path(msg->connect.path, "udp", "data", &slot)) {
        int ret = slot_check(udp_fd, udp_owner, slot, ctp->info.pid);

        if (ret != EOK) {
            free(ocb);
            netd_unlock(ctp, msg, NULL);
            return ret;
        }
        ocb->kind = NETD_UDP_DATA;
        ocb->slot = slot;
        ocb->owner = ctp->info.pid;
    } else if (!strcmp(msg->connect.path, "ipifc")) {
        if ((msg->connect.ioflag & _IO_FLAG_WR) != 0) {
            free(ocb);
            netd_unlock(ctp, msg, NULL);
            return EROFS;
        }
        ocb->kind = NETD_TEXT;
        ocb->len = rtmux_lkl_text_format(ocb->text, sizeof(ocb->text),
                                         "if0 10.0.2.15/24 up\n");
    } else if (!strcmp(msg->connect.path, "route")) {
        if ((msg->connect.ioflag & _IO_FLAG_WR) != 0) {
            free(ocb);
            netd_unlock(ctp, msg, NULL);
            return EROFS;
        }
        ocb->kind = NETD_TEXT;
        ocb->len = rtmux_lkl_text_format(ocb->text, sizeof(ocb->text),
                                         "default 10.0.2.2\n");
    } else if (!strcmp(msg->connect.path, "stats")) {
        struct rtmux_lkl_host_stats stats;
        struct rtmux_lkl_prio_stats prio;
        char ioserv_stats[IOSERV_REPLY_COUNTERS_MAX + 1];

        /* The text is the format below with its two %s filled and its counters
         * at 20 digits (a %llu is 4 characters of the format), so the bound
         * comes from the format itself.
         */
        _Static_assert(sizeof(NETD_STATS_FMT) - 1 - 2 * 2 +
                               sizeof(RTMUX_LKL_NETD_CMDLINE) - 1 +
                               IOSERV_REPLY_COUNTERS_MAX +
                               (0 NETD_STATS_BEFORE(NETD_STATS_ONE)
                                    NETD_STATS_AFTER(NETD_STATS_ONE)) *
                                   16 <
                           sizeof(((struct netd_ocb *) 0)->text),
                       "/net/stats must fit the ocb text buffer");

        if ((msg->connect.ioflag & _IO_FLAG_WR) != 0) {
            free(ocb);
            netd_unlock(ctp, msg, NULL);
            return EROFS;
        }
        rtmux_lkl_host_stats(&stats);
        rtmux_lkl_prio_stats(&prio);
        (void) ioserv_reply_counters_format(ioserv_stats, sizeof(ioserv_stats));
        ocb->kind = NETD_TEXT;
        ocb->len = rtmux_lkl_text_format(
            ocb->text, sizeof(ocb->text), NETD_STATS_FMT,
            RTMUX_LKL_NETD_CMDLINE NETD_STATS_BEFORE(NETD_STATS_ARG),
            ioserv_stats NETD_STATS_AFTER(NETD_STATS_ARG));
    } else if (!strcmp(msg->connect.path, "dns")) {
        ocb->kind = NETD_DNS;
        ocb->len = rtmux_lkl_text_format(
            ocb->text, sizeof(ocb->text), "nameserver %u.%u.%u.%u %u\n",
            dns_addr[0], dns_addr[1], dns_addr[2], dns_addr[3], dns_addr[4]);
    } else if (!strcmp(msg->connect.path, "ping")) {
        ocb->kind = NETD_PING;
    } else {
        free(ocb);
        netd_unlock(ctp, msg, NULL);
        return ENOENT;
    }
    if (ocb->len >= sizeof(ocb->text))
        ocb->len = sizeof(ocb->text) - 1;
    if (ioserv_open_bind(ctp, ocb, NULL) == -1) {
        int saved = errno;

        /* A clone reserved a scarce slot above; don't leak it if the bind that
         * would let the client ever close it fails.
         */
        if (ocb->kind == NETD_TCP_CLONE)
            slot_close(tcp_fd, tcp_owner, ocb->slot);
        else if (ocb->kind == NETD_UDP_CLONE)
            slot_close(udp_fd, udp_owner, ocb->slot);
        free(ocb);
        netd_unlock(ctp, msg, NULL);
        return saved;
    }
    netd_unlock(ctp, msg, NULL);
    return EOK;
}

/* Whether a read or write of ocb with xtype is not to block: the request's own
 * flag, else the open's O_NONBLOCK.
 */
static bool netd_nonblock(const struct netd_ocb *ocb, uint32_t xtype)
{
    if (xtype & _IO_XFLAG_BLOCK)
        return false;
    return (xtype & _IO_XFLAG_NONBLOCK) || (ocb->ioflag & O_NONBLOCK);
}

/* A new entry for the request of ctp on ocb, in direction dir, with len bytes
 * of data; NULL when out of memory.
 */
static struct netd_park *netd_park_new(const ioserv_context_t *ctp,
                                       const struct netd_ocb *ocb,
                                       int dir,
                                       size_t len)
{
    struct netd_park *p = malloc(sizeof(*p) + len);

    if (p)
        *p = (struct netd_park) {.ocb = ocb,
                                 .scoid = ctp->info.scoid,
                                 .coid = ctp->info.coid,
                                 .rcvid = ctp->rcvid,
                                 .prio = ctp->info.priority,
                                 .dir = dir,
                                 .len = len};
    return p;
}

/* Park p, made by netd_park_new for the request of ctp, on its slot's socket
 * fd, to be served once the watcher sees the socket ready, or in the parker's
 * next pass when now is set (a write netd_park_send stopped with more to read).
 * Takes p, which it frees if it answers at once instead.
 *
 * Returns IOSERV_NOREPLY, or the errno to answer with.
 */
static int netd_park_queue(ioserv_context_t *ctp,
                           const struct netd_ocb *ocb,
                           int fd,
                           struct netd_park *p,
                           bool now)
{
    struct netd_watch *w = ocb_watch(ocb);
    int dir = p->dir;
    unsigned bit = dir == NETD_PARK_RD ? NETD_WATCH_IN : NETD_WATCH_OUT;
    struct netd_park **tail;
    unsigned kick;

    /* Until it is answered, the threads that finish it run at its client's
     * priority (prio.c), as the dispatch thread serving it would have.
     */
    rtmux_lkl_prio_hold(p->prio);
    rtmux_lkl_lock(&netd_watch_lock);
    for (tail = &w->park[dir]; *tail; tail = &(*tail)->next)
        ;
    *tail = p;

    /* An unblock handled before the entry was on the list found nothing to mark
     * (netd_unblock does not wait for the admission lock), but the client's
     * request for it is already recorded: look again now.
     */
    if (netd_unblock_asked(ctp->rcvid)) {
        *tail = NULL;
        pthread_mutex_unlock(&netd_watch_lock);
        rtmux_lkl_prio_drop(p->prio);
        free(p);
        return EINTR;
    }
    w->fd = fd;
    if (now) {
        w->serve = true;
        netd_park_pending = true;
        pthread_cond_signal(&netd_park_cond);
        pthread_mutex_unlock(&netd_watch_lock);
        return IOSERV_NOREPLY;
    }
    kick = bit & ~w->set;
    pthread_cond_signal(&netd_watch_cond);
    pthread_mutex_unlock(&netd_watch_lock);
    if (kick)
        netd_kick();
    return IOSERV_NOREPLY;
}

/* Park the request on its slot's socket fd, a read of len bytes (src NULL) or a
 * write of the len bytes at src after base bytes were sent, and let the watcher
 * poll the socket for it. A client already asked to be unblocked is answered at
 * once instead: a signal that came before the request was parked found nothing
 * to unblock (netd_unblock), so it is honored here.
 *
 * Returns IOSERV_NOREPLY, or the errno to answer with.
 */
static int netd_park(ioserv_context_t *ctp,
                     const struct netd_ocb *ocb,
                     int fd,
                     const char *src,
                     size_t len,
                     size_t base)
{
    struct netd_park *p;

    if (netd_unblock_asked(ctp->rcvid))
        return EINTR;
    p = netd_park_new(ctp, ocb, src ? NETD_PARK_WR : NETD_PARK_RD, len);
    if (!p)
        return ENOMEM;
    p->base = base;
    if (src)
        memcpy(p->data, src, len);
    return netd_park_queue(ctp, ocb, fd, p, false);
}

/* What netd_park_send returns when it stopped at its piece with more to read:
 * the write is served again in the parker's next pass, not left to wait for
 * POLLOUT, which LKL reports only once a third of the send buffer is free.
 */
#define NETD_PARK_MORE (-1)

/* Send what p, a write, holds on the socket fd without waiting, stopping first
 * when the client asked to be unblocked, as a transfer in pieces does in
 * lkl-fsd.
 *
 * Returns EOK once it is all sent, EAGAIN when the socket is full, EINTR, or
 * the errno of a failed send.
 */
static int netd_park_flush(struct netd_park *p, int fd)
{
    while (p->off < p->len) {
        long ret;

        if (netd_unblock_asked(p->rcvid))
            return EINTR;
        ret = lkl_sys_sendto(fd, p->data + p->off, p->len - p->off,
                             NETD_MSG_DONTWAIT, NULL, 0);
        if (ret < 0)
            return ret == -LKL_EAGAIN ? EAGAIN : lkl_errno(ret);
        p->off += (size_t) ret;
    }
    return EOK;
}

/* Send what p, a write, still holds on the socket fd, then read in and send the
 * next piece still in the client's message, if any. One piece at most is read
 * per call, so no request holds the admission lock across a whole large write.
 * Called with the admission lock held.
 *
 * Returns EOK once all is sent, EAGAIN when the socket is full, NETD_PARK_MORE
 * when the piece read here is sent and more is still to read, EINTR when the
 * client asked to be unblocked, or the errno of a failed send or read; p's base
 * and off say how much went out.
 */
static int netd_park_send(struct netd_park *p, int fd)
{
    int err = netd_park_flush(p, fd);

    if (err != EOK || p->more == 0)
        return err;

    size_t n = p->more < NETD_PIECE ? p->more : NETD_PIECE;
    int got = msg_read(p->rcvid, p->data, (int) n, (int) p->from);

    if (got < 0)
        return errno;
    if (got == 0) /* the client's message ends early */
        return EOK;
    p->base += p->len;
    p->off = 0;
    p->len = (size_t) got;
    p->from += (size_t) got;
    p->more -= (size_t) got;
    err = netd_park_flush(p, fd);
    return err == EOK && p->more > 0 ? NETD_PARK_MORE : err;
}

static pthread_key_t netd_dgram_key;
static pthread_once_t netd_dgram_once = PTHREAD_ONCE_INIT;
static int netd_dgram_key_err;

static void netd_dgram_key_init(void)
{
    netd_dgram_key_err = pthread_key_create(&netd_dgram_key, free);
}

/* This handler thread's buffer for a datagram larger than its receive buffer,
 * made on first use and kept: ioserv replies from it once the handler returns
 * and the admission lock is released, before the thread takes another request.
 */
static char *netd_dgram_buf(void)
{
    char *b;

    pthread_once(&netd_dgram_once, netd_dgram_key_init);
    if (netd_dgram_key_err != 0)
        return NULL;
    b = pthread_getspecific(netd_dgram_key);
    if (!b && (b = malloc(NETD_DGRAM_MAX)) != NULL &&
        pthread_setspecific(netd_dgram_key, b) != 0) {
        free(b);
        b = NULL;
    }
    return b;
}

static int netd_read(ioserv_context_t *ctp,
                     io_read_t *msg,
                     struct netd_ocb *ocb)
{
    char *buf = (char *) (void *) msg;
    size_t nbytes;

    if (!(ocb->ioflag & _IO_FLAG_RD))
        return EBADF;
    nbytes = msg->i.nbytes;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    if (ocb->kind == NETD_DIR)
        return netd_readdir(ctp, msg, ocb);

    /* buf aliases the receive message; never read past it. A datagram is read
     * whole, into the thread's own buffer when it may not fit (a request with a
     * rcvid to reply to): what a shorter read leaves of it is lost.
     */
    if (ocb->kind == NETD_UDP_DATA && ctp->rcvid > 0) {
        if (nbytes > NETD_DGRAM_MAX)
            nbytes = NETD_DGRAM_MAX;
    } else if (nbytes > ioserv_msg_room(ctp)) {
        nbytes = ioserv_msg_room(ctp);
    }
    if (ocb->kind == NETD_TCP_DATA || ocb->kind == NETD_UDP_DATA) {
        long ret;
        int *slots = ocb->kind == NETD_TCP_DATA ? tcp_fd : udp_fd;
        int fd;

        int check = slot_check(
            slots, ocb->kind == NETD_TCP_DATA ? tcp_owner : udp_owner,
            ocb->slot, ctp->info.pid);

        if (check != EOK)
            return check;
        fd = slots[ocb->slot];
        if (fd < 0)
            return ENOTCONN;
        if (nbytes == 0) { /* would take a datagram for nothing, or wait */
            _IO_SET_READ_NBYTES(ctp, 0);
            return EOK;
        }
        if (ocb_watch(ocb)->park[NETD_PARK_RD]) {
            /* The reads parked before this one take the data first; the lists
             * change only under the admission lock, which this holds.
             */
            if (netd_nonblock(ocb, msg->i.xtype))
                return EAGAIN;
            return netd_park(ctp, ocb, fd, NULL, nbytes, 0);
        }
        if (nbytes > ioserv_msg_room(ctp) && !(buf = netd_dgram_buf()))
            return ENOMEM;
        ret = lkl_sys_recvfrom(fd, buf, nbytes, NETD_MSG_DONTWAIT, NULL, NULL);
        if (ret == -LKL_EAGAIN && !netd_nonblock(ocb, msg->i.xtype))
            return netd_park(ctp, ocb, fd, NULL, nbytes, 0);
        if (ret < 0)
            return lkl_errno(ret);
        _IO_SET_READ_NBYTES(ctp, (size_t) ret);
        return ret > 0 ? IOSERV_PTR(ctp, buf, (size_t) ret) : EOK;
    }
    if (ocb->kind == NETD_TCP_CTL || ocb->kind == NETD_UDP_CTL) {
        int *slots = ocb->kind == NETD_TCP_CTL ? tcp_fd : udp_fd;
        int fd;

        pid_t *owners = ocb->kind == NETD_TCP_CTL ? tcp_owner : udp_owner;
        int check = slot_check(slots, owners, ocb->slot, ctp->info.pid);

        if (check != EOK)
            return check;
        fd = slots[ocb->slot];
        ocb->len = rtmux_lkl_text_format(ocb->text, sizeof(ocb->text), "%s\n",
                                         fd >= 0 ? "connected" : "closed");
    } else if (ocb->kind == NETD_DNS) {
        ocb->len = rtmux_lkl_text_format(
            ocb->text, sizeof(ocb->text), "nameserver %u.%u.%u.%u %u\n",
            dns_addr[0], dns_addr[1], dns_addr[2], dns_addr[3], dns_addr[4]);
    }
    if (ocb->pos >= (off_t) ocb->len) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return EOK;
    }
    if (nbytes > ocb->len - (size_t) ocb->pos)
        nbytes = ocb->len - (size_t) ocb->pos;
    memcpy(buf, ocb->text + ocb->pos, nbytes);
    ocb->pos += (off_t) nbytes;
    _IO_SET_READ_NBYTES(ctp, nbytes);
    return nbytes > 0 ? IOSERV_PTR(ctp, buf, nbytes) : EOK;
}

/* A write to a data socket of want bytes, more than the nbytes received at buf
 * (skip bytes into the message): a datagram, sent whole, or a blocking stream
 * write, carried in pieces of NETD_PIECE. It sends what the socket takes now of
 * at most two pieces (netd_park_send) and parks the rest.
 */
static int netd_write_large(ioserv_context_t *ctp,
                            io_write_t *msg,
                            struct netd_ocb *ocb,
                            int fd,
                            const char *buf,
                            size_t nbytes,
                            size_t skip,
                            size_t want)
{
    bool dgram = ocb->kind == NETD_UDP_DATA;
    size_t cap = dgram || want < NETD_PIECE ? want : NETD_PIECE;
    struct netd_park *p = netd_park_new(ctp, ocb, NETD_PARK_WR, cap);
    size_t done;
    int err;

    if (!p)
        return ENOMEM;
    memcpy(p->data, buf, nbytes < cap ? nbytes : cap);
    if (cap > nbytes) {
        int got = ioserv_msgread(ctp, p->data + nbytes, (int) (cap - nbytes),
                                 (int) (skip + nbytes));

        /* A message that ends early carries a stream's write as far as it goes,
         * but not a datagram, which is sent whole or not at all.
         */
        if (got < 0 || (dgram && (size_t) got != cap - nbytes)) {
            int e = got < 0 ? errno : EINVAL;

            free(p);
            return e;
        }
        if ((size_t) got < cap - nbytes)
            want = p->len = nbytes + (size_t) got;
    }
    p->more = want - p->len;
    p->from = (size_t) ctp->offset + skip + p->len;

    /* The rest of a parked write goes out first, as for a short write. */
    err = ocb_watch(ocb)->park[NETD_PARK_WR] ? EAGAIN : netd_park_send(p, fd);
    done = p->base + p->off;
    if ((err == EAGAIN && !netd_nonblock(ocb, msg->i.xtype)) ||
        err == NETD_PARK_MORE) {
        err = netd_park_queue(ctp, ocb, fd, p, err == NETD_PARK_MORE);
        if (err == IOSERV_NOREPLY || done == 0)
            return err;
    } else {
        free(p);
        if (done == 0 && err != EOK)
            return err;
    }
    _IO_SET_WRITE_NBYTES(ctp, done);
    return EOK;
}

static int netd_write(ioserv_context_t *ctp,
                      io_write_t *msg,
                      struct netd_ocb *ocb)
{
    size_t nbytes;
    size_t skip = sizeof(msg->i);
    char *buf;

    if (msg->i.nbytes < 0)
        return EINVAL;
    if (!(ocb->ioflag & _IO_FLAG_WR))
        return EBADF;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    if (ctp->msg_max_size < skip)
        return EINVAL;
    nbytes = (size_t) msg->i.nbytes;
    if (nbytes > ctp->msg_max_size - skip)
        nbytes = ctp->msg_max_size - skip;
    if ((size_t) ctp->size < skip + nbytes)
        nbytes = (size_t) ctp->size > skip ? (size_t) ctp->size - skip : 0;
    buf = (char *) (void *) msg + skip;
    if (ocb->kind == NETD_TCP_CTL || ocb->kind == NETD_UDP_CTL) {
        unsigned addr[5];
        char cmd[80];
        int *slots = ocb->kind == NETD_TCP_CTL ? tcp_fd : udp_fd;
        pid_t *owners = ocb->kind == NETD_TCP_CTL ? tcp_owner : udp_owner;
        int ret;

        if (nbytes >= sizeof(cmd))
            return EINVAL;
        ret = slot_check(slots, owners, ocb->slot, ctp->info.pid);
        if (ret != EOK)
            return ret;
        memcpy(cmd, buf, nbytes);
        cmd[nbytes] = '\0';
        if (parse_connect(cmd, addr) == 0) {
            if (ocb->kind == NETD_TCP_CTL)
                ret = tcp_connect(addr[0], addr[1], addr[2], addr[3], addr[4],
                                  ocb->slot);
            else
                ret = udp_connect(addr[0], addr[1], addr[2], addr[3], addr[4],
                                  ocb->slot);

            if (ret != EOK)
                return ret;
        } else if (strncmp(cmd, "close", 5) == 0 && at_line_end(cmd + 5)) {
            if (ocb->kind == NETD_TCP_CTL)
                slot_close(tcp_fd, tcp_owner, ocb->slot);
            else
                slot_close(udp_fd, udp_owner, ocb->slot);
        } else {
            return EINVAL;
        }
        _IO_SET_WRITE_NBYTES(ctp, nbytes);
        return EOK;
    }
    if (ocb->kind == NETD_DNS) {
        unsigned addr[5];
        char cmd[80];

        if (nbytes >= sizeof(cmd))
            return EINVAL;
        memcpy(cmd, buf, nbytes);
        cmd[nbytes] = '\0';
        if (parse_nameserver(cmd, addr) != 0)
            return EINVAL;
        memcpy(dns_addr, addr, sizeof(dns_addr));
        _IO_SET_WRITE_NBYTES(ctp, nbytes);
        return EOK;
    }
    if (ocb->kind == NETD_PING) {
        unsigned addr[4];
        unsigned timeout;
        char cmd[32];
        int ret;

        if (nbytes >= sizeof(cmd))
            return EINVAL;
        memcpy(cmd, buf, nbytes);
        cmd[nbytes] = '\0';
        if (parse_ping_line(cmd, addr, &timeout) != 0)
            return EINVAL;
        if (crash_on_ping) {
            if (netd_dpp && netd_path_id != -1)
                (void) ioserv_detach(netd_dpp, netd_path_id,
                                     IOSERV_DETACH_PATHNAME);
            rtmux_lkl_netdev_crash_after_tx(true);
        }
        ret = icmp_ping(addr[0], addr[1], addr[2], addr[3], timeout, ocb->text,
                        sizeof(ocb->text));
        if (ret < 0)
            return lkl_errno(ret);
        ocb->len = strlen(ocb->text);
        ocb->pos = 0;
        _IO_SET_WRITE_NBYTES(ctp, nbytes);
        return EOK;
    }
    if (ocb->kind == NETD_TCP_DATA || ocb->kind == NETD_UDP_DATA) {
        long ret;
        size_t sent;
        int *slots = ocb->kind == NETD_TCP_DATA ? tcp_fd : udp_fd;
        int fd;

        pid_t *owners = ocb->kind == NETD_TCP_DATA ? tcp_owner : udp_owner;
        int check = slot_check(slots, owners, ocb->slot, ctp->info.pid);

        if (check != EOK)
            return check;
        fd = slots[ocb->slot];
        if (fd < 0)
            return ENOTCONN;

        /* All the client sent, past what arrived here: a datagram goes whole
         * (EMSGSIZE past the IPv4 limit, EINVAL when the message does not carry
         * all of it, as a part of a combined message may not), and a blocking
         * stream write in full; a non-blocking one may stop at what arrived.
         */
        size_t want = ioserv_payload_sent(ctp, skip);

        if (want > (size_t) msg->i.nbytes)
            want = (size_t) msg->i.nbytes;
        if (ocb->kind == NETD_UDP_DATA && want < (size_t) msg->i.nbytes)
            return EINVAL;
        if (ocb->kind == NETD_UDP_DATA && want > NETD_DGRAM_MAX)
            return EMSGSIZE;

        /* msg_read takes an int offset into the message: a stream write that
         * would run past it is carried that far, a short count.
         */
        if (want > (size_t) INT_MAX - ((size_t) ctp->offset + skip))
            want = (size_t) INT_MAX - ((size_t) ctp->offset + skip);
        if (want == 0) {
            _IO_SET_WRITE_NBYTES(ctp, 0);
            return EOK;
        }
        if (want > nbytes &&
            (ocb->kind == NETD_UDP_DATA || !netd_nonblock(ocb, msg->i.xtype)))
            return netd_write_large(ctp, msg, ocb, fd, buf, nbytes, skip, want);
        if (ocb_watch(ocb)->park[NETD_PARK_WR]) {
            /* The rest of a parked write goes out first: sending this now would
             * put its bytes ahead of that rest in the stream.
             */
            if (netd_nonblock(ocb, msg->i.xtype))
                return EAGAIN;
            return netd_park(ctp, ocb, fd, buf, nbytes, 0);
        }
        ret = lkl_sys_sendto(fd, buf, nbytes, NETD_MSG_DONTWAIT, NULL, 0);
        if (ret < 0 && ret != -LKL_EAGAIN)
            return lkl_errno(ret);
        sent = ret < 0 ? 0 : (size_t) ret;
        if (sent < nbytes && !netd_nonblock(ocb, msg->i.xtype)) {
            /* A blocking write waits for room for the rest: a datagram is sent
             * whole or not at all, so only a stream parks a remainder.
             */
            int err = netd_park(ctp, ocb, fd, buf + sent, nbytes - sent, sent);

            if (err == IOSERV_NOREPLY || sent == 0)
                return err;
        } else if (sent == 0) {
            return EAGAIN;
        }
        _IO_SET_WRITE_NBYTES(ctp, sent);
        return EOK;
    }
    return EROFS;
}

/* The _NOTIFY_COND_* conditions LKL poll revents satisfy. Hangup and error end
 * every wait, since poll reports them whatever was asked for.
 */
static unsigned socket_conds(short rev)
{
    unsigned sat = 0;

    if (rev & (LKL_POLLIN | LKL_POLLHUP | LKL_POLLERR | LKL_POLLNVAL))
        sat |= _NOTIFY_COND_INPUT;
    if (rev & (LKL_POLLOUT | LKL_POLLHUP | LKL_POLLERR | LKL_POLLNVAL))
        sat |= _NOTIFY_COND_OUTPUT;
    return sat;
}

/* The conditions an LKL socket satisfies now, as _NOTIFY_COND_* bits in *sat,
 * with its hangup and error in *hup as POLL* codes. A socket that cannot be
 * polled is in error, but LKL running out of memory is not the socket's fault:
 * that returns ENOMEM, so poll() fails instead of reporting POLLERR.
 */
static int socket_ready(int fd, unsigned *sat, unsigned *hup)
{
    struct lkl_pollfd pfd = {.fd = fd, .events = LKL_POLLIN | LKL_POLLOUT};
    long ret = lkl_sys_poll(&pfd, 1, 0);

    if (ret == -LKL_ENOMEM)
        return ENOMEM;
    *hup = 0;
    if (ret < 0 || (pfd.revents & LKL_POLLNVAL))
        pfd.revents = LKL_POLLERR;
    *sat = socket_conds(pfd.revents);
    if (pfd.revents & LKL_POLLHUP)
        *hup |= POLLHUP;
    if (pfd.revents & LKL_POLLERR)
        *hup |= POLLERR;
    return EOK;
}

/* The NETD_WATCH_* bits a request's conditions need the watcher to poll for: a
 * request with none waits for hangup or error alone.
 */
static unsigned netd_watch_bits(unsigned flags)
{
    unsigned bits = 0;

    /* A condition comes in either form, the nibble or the POLL* code, as
     * ioserv_notify accepts them.
     */
    flags = (flags & ~(unsigned) _NOTIFY_COND_EXTEN) | flags >> 28;
    if (flags & (1u << IOSERV_NOTIFY_INPUT))
        bits |= NETD_WATCH_IN;
    if (flags & (1u << IOSERV_NOTIFY_OUTPUT))
        bits |= NETD_WATCH_OUT;
    return bits ? bits : NETD_WATCH_HUP;
}

/* _IO_NOTIFY for poll() and select(). A data socket's readiness is the LKL
 * socket's: input once a read would not wait (data, end of stream or an error),
 * output once a write would not. A slot without a socket fails reads and writes
 * at once, so it reports POLLERR. The other nodes are text that never waits.
 * The arm is recorded after the check; data that arrives in between is still
 * there when the watcher polls the socket, so it is not lost.
 */
static int netd_notify_data(ioserv_context_t *ctp,
                            io_notify_t *msg,
                            struct netd_ocb *ocb)
{
    struct netd_watch *w;
    unsigned sat, hup, gen;
    unsigned flags = msg->i.flags; /* ioserv_notify overwrites the request */
    unsigned armed;
    unsigned kick = 0;
    int *slots;
    int fd, ret;

    slots = ocb->kind == NETD_TCP_DATA ? tcp_fd : udp_fd;
    w = watch_for(slots, ocb->slot);

    /* No admission lock here (see IOSERV_OPS_NOTIFY_UNLOCKED): the slot is read
     * and the arm made under netd_watch_lock, which every slot write takes. The
     * socket is checked between the two, outside the lock, so the slot's
     * generation says whether it is still the socket that was checked: LKL
     * gives a closed socket's number to the next one, so the number cannot. A
     * slot that changed is checked again; it cannot be answered as ready, as a
     * poll pass would take that for the socket's own readiness. Once the
     * retries are spent the slot is pinned and the socket is checked once more
     * with the lock dropped, while a store to the slot waits, so the answer is
     * never a guess.
     */
    for (unsigned tries = 0;; tries++) {
        bool pinned = tries >= netd_notify_retries;
        if (pinned)
            rtmux_lkl_lock(&w->pin);
        rtmux_lkl_lock(&netd_watch_lock);
        ret = slot_check(slots,
                         ocb->kind == NETD_TCP_DATA ? tcp_owner : udp_owner,
                         ocb->slot, ctp->info.pid);
        fd = ret == EOK ? slots[ocb->slot] : -1;
        gen = w->gen;
        if (ret == EOK && fd >= 0 && pinned) {
            /* Retries spent: the slot is pinned, so a store to it waits, and
             * the socket is checked once more with the lock dropped, which
             * keeps the watcher and the other slots from waiting on LKL. The
             * slot cannot change meanwhile, so the answer is true: not-ready is
             * never guessed.
             */
            pthread_mutex_unlock(&netd_watch_lock);
            ret = socket_ready(fd, &sat, &hup);
            rtmux_lkl_lock(&netd_watch_lock);
            pthread_mutex_unlock(&w->pin);
            if (ret != EOK) {
                pthread_mutex_unlock(&netd_watch_lock);
                return ret;
            }
            break;
        }
        pthread_mutex_unlock(&netd_watch_lock);
        if (pinned)
            pthread_mutex_unlock(&w->pin);
        if (ret != EOK)
            return ret;
        if (fd < 0)
            return ioserv_notify_ready(ctp, msg, POLLERR);
        if ((ret = socket_ready(fd, &sat, &hup)) != EOK)
            return ret;

        rtmux_lkl_lock(&netd_watch_lock);
        if (w->gen == gen)
            break;
        pthread_mutex_unlock(&netd_watch_lock);
    }
    w->fd = fd;
    ret = ioserv_notify(ctp, msg, w->lists, sat, hup, NULL);

    /* What is armed now of what was asked, once the request armed: one that
     * waits (EAGAIN), or one answered at once (a transition or poll arm), not
     * one refused. Only an arm that adds to what the watcher polls needs a
     * kick; the rest is in its set already, and is woken from there.
     */
    armed = netd_watch_bits(flags) &
            netd_list_bits(ioserv_notify_mine(ctp, w->lists));
    if (armed && (ret == EAGAIN || ret == IOSERV_NPARTS(1))) {
        kick = armed & ~w->set;
        netd_poll_arms++;
        netd_poll_kicks += kick != 0;
        pthread_cond_signal(&netd_watch_cond);
    }
    pthread_mutex_unlock(&netd_watch_lock);
    if (kick)
        netd_kick();
    return ret;
}

static int netd_notify(ioserv_context_t *ctp,
                       io_notify_t *msg,
                       struct netd_ocb *ocb)
{
    unsigned flags = msg->i.flags; /* netd_notify_data overwrites it */
    int ret;

    if (ocb->kind != NETD_TCP_DATA && ocb->kind != NETD_UDP_DATA)
        return ioserv_notify_ready(ctp, msg, 0);
    ret = netd_notify_data(ctp, msg, ocb);
    if (ret == ENOMEM) {
        /* The poll fails, so the caller's arms for what it asked go: one it
         * would have disarmed with this request would otherwise hold the floor
         * on.
         */
        struct netd_watch *w = ocb_watch(ocb);

        rtmux_lkl_lock(&netd_watch_lock);
        ioserv_notify_cancel(ctp, w->lists, flags);
        pthread_mutex_unlock(&netd_watch_lock);
    }
    return ret;
}

/* A closed open takes its arms with it; only a data node makes any. */
static int netd_close_dup(ioserv_context_t *ctp,
                          io_close_t *msg,
                          struct netd_ocb *ocb)
{
    struct netd_watch *w;
    bool parked;

    (void) msg;
    if (ocb->kind != NETD_TCP_DATA && ocb->kind != NETD_UDP_DATA)
        return EOK;
    w = ocb_watch(ocb);
    rtmux_lkl_lock(&netd_watch_lock);
    ioserv_notify_remove(ctp, w->lists);
    parked = w->park[NETD_PARK_RD] || w->park[NETD_PARK_WR];
    pthread_mutex_unlock(&netd_watch_lock);
    if (!parked)
        return EOK;

    /* A read or write parked on the descriptor being closed ends with EBADF:
     * the open may live on in a duplicate, and the unblock of a client whose
     * descriptor is gone never reaches netd_unblock. The lists change only
     * under the admission lock.
     */
    rtmux_lkl_admission_wait(ctp, NULL, ocb);
    rtmux_lkl_lock(&netd_watch_lock);
    park_fail(w, ocb, &ctp->info, EBADF);
    pthread_mutex_unlock(&netd_watch_lock);
    netd_unlock(ctp, NULL, ocb);
    return EOK;
}

/* Add w to the watcher's poll set when a poller is armed on it, and note what
 * the set holds for it and which socket that is. Called with netd_watch_lock
 * held.
 */
static void watch_collect(struct netd_watch *w,
                          struct lkl_pollfd *pfd,
                          struct netd_watch **who,
                          unsigned *gens,
                          int *n)
{
    short events = 0;

    w->set = 0;
    if (w->fd < 0)
        return;
    if (ioserv_notify_armed(w->lists, IOSERV_NOTIFY_INPUT, 1)) {
        events |= LKL_POLLIN;
        w->set |= NETD_WATCH_IN;
    }
    if (ioserv_notify_armed(w->lists, IOSERV_NOTIFY_OUTPUT, 1)) {
        events |= LKL_POLLOUT;
        w->set |= NETD_WATCH_OUT;
    }
    if (ioserv_notify_armed(w->lists, IOSERV_NOTIFY_OBAND, 1))
        w->set |= NETD_WATCH_HUP; /* poll reports it whatever events say */
    if (w->park[NETD_PARK_RD] && !w->serve) {
        events |= LKL_POLLIN;
        w->set |= NETD_WATCH_IN;
    }
    if (w->park[NETD_PARK_WR] && !w->serve) {
        events |= LKL_POLLOUT;
        w->set |= NETD_WATCH_OUT;
    }
    if (!w->set)
        return;
    pfd[*n] = (struct lkl_pollfd) {.fd = w->fd, .events = events};
    gens[*n] = w->gen;
    who[(*n)++] = w;
}

/* Move p, finished with err, from its list to *done, to be answered by
 * park_answer once the admission lock is released: a client answered with the
 * lock still held would find it busy (EAGAIN) on its next request.
 */
static void park_done(struct netd_park **from,
                      struct netd_park *p,
                      int err,
                      struct netd_park **done)
{
    rtmux_lkl_lock(&netd_watch_lock);
    *from = p->next;
    pthread_mutex_unlock(&netd_watch_lock);
    p->err = err;
    p->next = *done;
    *done = p;
}

static void park_answer(struct netd_park *done)
{
    while (done) {
        struct netd_park *p = done;

        done = p->next;
        park_finish(p, p->err);
    }
}

/* Finish what can be finished of w's parked requests, oldest first, on the
 * slot's socket now: a read that finds data, end of file or an error, a write
 * that sends the rest or fails, moving them to *done (one an unblock marked is
 * answered by netd_parker after this). A request that still finds the socket
 * not ready stays parked, and so do those behind it. Called with the admission
 * lock held, which every change to the slot and its parked lists holds too.
 *
 * Returns whether a write stopped at its piece with more to read, for the
 * parker to serve w again in its next pass.
 */
static bool park_service(struct netd_watch *w, int fd, struct netd_park **done)
{
    for (int d = NETD_PARK_RD; d <= NETD_PARK_WR; d++) {
        struct netd_park *p;

        while ((p = w->park[d]) != NULL) {
            int err = EOK;

            if (d == NETD_PARK_RD) {
                long ret = lkl_sys_recvfrom(fd, p->data, p->len,
                                            NETD_MSG_DONTWAIT, NULL, NULL);

                if (ret == -LKL_EAGAIN)
                    break;
                if (ret < 0)
                    err = lkl_errno(ret);
                else
                    p->len = (size_t) ret;
            } else {
                err = netd_park_send(p, fd);
                if (err == NETD_PARK_MORE)
                    return true;
                if (err == EAGAIN)
                    break;
            }
            park_done(&w->park[d], p, err, done);
        }
    }
    return false;
}

/* Finish the parked requests of the slots the watcher handed over, then give
 * the slots back to the watcher. The requests are served like any other, under
 * the admission lock, which every change to a slot holds: a slot that changed
 * since the watcher's poll has failed its parked requests already.
 */
static void *netd_parker(void *arg)
{
    (void) arg;
    rtmux_lkl_prio_join(rtmux_lkl_prio_base());
    for (;;) {
        struct netd_park *done = NULL;
        bool again = false;

        rtmux_lkl_lock(&netd_watch_lock);
        while (!netd_park_pending)
            rtmux_lkl_cond_wait(&netd_park_cond, &netd_watch_lock);
        netd_park_pending = false;
        pthread_mutex_unlock(&netd_watch_lock);

        rtmux_lkl_admission_wait(NULL, NULL, NULL);
        for (int i = 0; i < 2 * NETD_SLOTS; i++) {
            struct netd_watch *w =
                i < NETD_SLOTS ? &tcp_watch[i] : &udp_watch[i - NETD_SLOTS];
            bool serve, more;

            rtmux_lkl_lock(&netd_watch_lock);
            serve = w->serve;
            pthread_mutex_unlock(&netd_watch_lock);
            if (!serve)
                continue;
            more = park_service(
                w, i < NETD_SLOTS ? tcp_fd[i] : udp_fd[i - NETD_SLOTS], &done);
            rtmux_lkl_lock(&netd_watch_lock);

            /* The entries an unblock marked, also those behind one still not
             * ready, end with EINTR (or a write's count so far). A mark made
             * after this sets serve again for the next pass.
             */
            for (int d = NETD_PARK_RD; d <= NETD_PARK_WR; d++) {
                struct netd_park **pp = &w->park[d], *p;

                while ((p = *pp) != NULL) {
                    if (!p->cancel) {
                        pp = &p->next;
                        continue;
                    }
                    *pp = p->next;
                    p->err = EINTR;
                    p->next = done;
                    done = p;
                }
            }
            w->serve = more && w->park[NETD_PARK_WR];
            netd_park_pending |= w->serve;
            again |=
                !w->serve && (w->park[NETD_PARK_RD] || w->park[NETD_PARK_WR]);
            pthread_cond_signal(&netd_watch_cond);
            pthread_mutex_unlock(&netd_watch_lock);
        }
        netd_unlock(NULL, NULL, NULL);
        park_answer(done);
        if (again)
            netd_kick();
    }
    return NULL;
}

/* Poll the armed sockets and wake their pollers; sleep while nothing is armed.
 * A socket closed while it is polled only wakes its pollers early: the socket
 * and its generation are checked against the watch again under the lock before
 * anyone is woken, so a number LKL gave to a new socket is not taken for the
 * one that was polled.
 */
static void *netd_watcher(void *arg)
{
    (void) arg;
    rtmux_lkl_prio_join(rtmux_lkl_prio_base());
    for (;;) {
        /* The sockets, then the kick eventfd last. */
        struct lkl_pollfd pfd[2 * NETD_SLOTS + 1];
        struct netd_watch *who[2 * NETD_SLOTS];
        unsigned gens[2 * NETD_SLOTS];
        int kick = netd_watch_kick >= 0;
        int n = 0;
        long ret;

        rtmux_lkl_lock(&netd_watch_lock);
        for (;;) {
            for (int i = 0; i < NETD_SLOTS; i++) {
                watch_collect(&tcp_watch[i], pfd, who, gens, &n);
                watch_collect(&udp_watch[i], pfd, who, gens, &n);
            }
            if (n)
                break;
            rtmux_lkl_cond_wait(&netd_watch_cond, &netd_watch_lock);
        }
        pthread_mutex_unlock(&netd_watch_lock);

        if (kick)
            pfd[n] = (struct lkl_pollfd) {.fd = netd_watch_kick,
                                          .events = LKL_POLLIN};
        ret = lkl_sys_poll(pfd, n + kick,
                           kick ? NETD_WATCH_IDLE_MS : NETD_WATCH_MS);
        if (kick && pfd[n].revents) {
            uint64_t drain;

            (void) lkl_sys_read((unsigned int) netd_watch_kick, (char *) &drain,
                                sizeof drain);
        }
        rtmux_lkl_lock(&netd_watch_lock);
        for (int i = 0; i < n; i++) {
            unsigned sat = ret > 0 ? socket_conds(pfd[i].revents) : 0;
            int gone = who[i]->fd != pfd[i].fd || who[i]->gen != gens[i];

            who[i]->set = 0; /* the next pass collects it again */
            if (gone || !sat)
                continue;
            if (((sat & _NOTIFY_COND_INPUT) && who[i]->park[NETD_PARK_RD]) ||
                ((sat & _NOTIFY_COND_OUTPUT) && who[i]->park[NETD_PARK_WR])) {
                who[i]->serve = true;
                netd_park_pending = true;
                pthread_cond_signal(&netd_park_cond);
            }
            if (sat & _NOTIFY_COND_INPUT)
                ioserv_notify_trigger(who[i]->lists, 1, IOSERV_NOTIFY_INPUT);
            if (sat & _NOTIFY_COND_OUTPUT)
                ioserv_notify_trigger(who[i]->lists, 1, IOSERV_NOTIFY_OUTPUT);
            if (pfd[i].revents & (LKL_POLLHUP | LKL_POLLERR | LKL_POLLNVAL))
                ioserv_notify_trigger(who[i]->lists, 1, IOSERV_NOTIFY_OBAND);
        }
        pthread_mutex_unlock(&netd_watch_lock);
        if (ret < 0) {
            struct timespec ts = {.tv_nsec = NETD_WATCH_MS * 1000000L};

            nanosleep(&ts, NULL);
        }
    }
    return NULL;
}

static int netd_stat(ioserv_context_t *ctp,
                     io_stat_t *msg,
                     struct netd_ocb *ocb)
{
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.st_mode = ocb->kind == NETD_DIR ? S_IFDIR | 0555
                     : (ocb->kind == NETD_DNS || ocb->kind == NETD_PING)
                         ? S_IFREG | 0666
                         : S_IFREG | 0444;
    msg->o.st_nlink = 1;
    msg->o.st_size = (off_t) ocb->len;
    msg->o.st_blksize = 512;
    return IOSERV_PTR(ctp, &msg->o, sizeof(msg->o));
}

static int netd_close(ioserv_context_t *ctp,
                      void *reserved,
                      struct netd_ocb *ocb)
{
    (void) ctp;
    (void) reserved;
    rtmux_lkl_admission_wait(ctp, NULL, ocb);
    if (ocb->kind == NETD_TCP_DATA || ocb->kind == NETD_UDP_DATA) {
        struct netd_watch *w = ocb_watch(ocb);

        rtmux_lkl_lock(&netd_watch_lock);
        park_fail(w, ocb, NULL, EBADF);
        pthread_mutex_unlock(&netd_watch_lock);
    }

    /* Only while the slot is still this opener's: after a ctl "close", or the
     * dead-owner sweep, the slot may serve another process by now.
     */
    if (ocb->kind == NETD_TCP_DATA && tcp_owner[ocb->slot] == ocb->owner)
        slot_close(tcp_fd, tcp_owner, ocb->slot);
    else if (ocb->kind == NETD_UDP_DATA && udp_owner[ocb->slot] == ocb->owner)
        slot_close(udp_fd, udp_owner, ocb->slot);
    free(ocb);
    netd_unlock(ctp, NULL, ocb);
    return EOK;
}

static int netd_fdinfo(ioserv_context_t *ctp,
                       io_fdinfo_t *msg,
                       struct netd_ocb *ocb)
{
    if (ocb->kind != NETD_DIR)
        return ENOSYS;
    return ioserv_fdinfo_reply(ctp, msg, S_IFDIR | 0555, 0, 0, ocb->path);
}

/* A client blocked in a parked read or write was signalled or timed out: mark
 * its entry, if it is parked, and have the parker answer it with EINTR or a
 * write's count so far. This takes netd_watch_lock only, never the admission
 * lock: a dispatch thread waiting here for a request in flight would leave no
 * receiver to refuse the other senders with EAGAIN. One that is not parked yet
 * answers it itself when it parks (netd_park); one the parker is finishing gets
 * its answer from there.
 */
static int netd_unblock(ioserv_context_t *ctp,
                        io_notification_t *msg,
                        struct netd_ocb *ocb)
{
    struct netd_watch *w;
    bool found = false;

    (void) msg;
    if (ocb->kind != NETD_TCP_DATA && ocb->kind != NETD_UDP_DATA)
        return IOSERV_NOREPLY;
    if (!(ctp->info.flags & RTMUX_MI_UNBLOCK_REQ)) /* ioserv filled ctp->info */
        return IOSERV_NOREPLY;
    w = ocb_watch(ocb);
    rtmux_lkl_lock(&netd_watch_lock);
    for (int d = NETD_PARK_RD; d <= NETD_PARK_WR; d++) {
        for (struct netd_park *p = w->park[d]; p; p = p->next) {
            if (p->rcvid == ctp->rcvid) {
                p->cancel = true;
                found = true;
            }
        }
    }
    if (found) {
        w->serve = true;
        netd_park_pending = true;
        pthread_cond_signal(&netd_park_cond);
    }
    pthread_mutex_unlock(&netd_watch_lock);
    return IOSERV_NOREPLY;
}

/* F_GETFL and F_SETFL, so O_NONBLOCK can be set on an open data file. */
static int netd_devctl(ioserv_context_t *ctp,
                       io_devctl_t *msg,
                       struct netd_ocb *ocb)
{
    int oflag, err;

    if (msg->i.devctl_cmd == DEVCTL_GET_FLAGS) {
        oflag = io_oflag(ocb->ioflag, ~0u);
        return ioserv_devctl_reply(ctp, msg, &oflag, sizeof oflag);
    }
    if (msg->i.devctl_cmd == DEVCTL_SET_FLAGS) {
        if ((err = ioserv_devctl_int(ctp, msg, &oflag)) != EOK)
            return err;
        ocb->ioflag = io_setflag(ocb->ioflag, oflag);
        return EOK;
    }
    return ENOSYS;
}

static int netd_admission_lock(ioserv_context_t *ctp,
                               void *msg,
                               struct netd_ocb *ocb)
{
    return rtmux_lkl_admission_lock(ctp, msg, ocb);
}

static int netd_admission_unlock(ioserv_context_t *ctp,
                                 void *msg,
                                 struct netd_ocb *ocb)
{
    return netd_unlock(ctp, msg, ocb);
}

static const ioserv_connect_ops_t netd_connect_funcs = {
    .nfuncs = IOSERV_CONNECT_NFUNCS,
    .open = netd_open,
};

static const ioserv_ops_t netd_io_funcs = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .flags = IOSERV_OPS_NOTIFY_UNLOCKED,
    .read = netd_read,
    .write = netd_write,
    .close_ocb = netd_close,
    .stat = netd_stat,
    .notify = netd_notify,
    .close_dup = netd_close_dup,
    .fdinfo = netd_fdinfo,
    .devctl = netd_devctl,
    .unblock = netd_unblock,
    .lock_ocb = netd_admission_lock,
    .unlock_ocb = netd_admission_unlock,
};

static int serve_net(void)
{
    dispatch_t *dpp;

    dpp = rtmux_lkl_dispatch_begin("lkl-netd");
    if (!dpp)
        return -1;
    netd_path_id = ioserv_attach(dpp, NULL, "/net", _FTYPE_ANY, IOSERV_FLAG_DIR,
                                 &netd_connect_funcs, &netd_io_funcs, NULL);
    if (netd_path_id == -1) {
        fprintf(stderr, "lkl-netd: attach /net: %s\n", strerror(errno));
        return -1;
    }
    netd_dpp = dpp;
    {
        pthread_t tid;
        long kick = lkl_sys_eventfd2(0, LKL_O_NONBLOCK);
        int err;

        pthread_mutexattr_t attr;
        if ((err = pthread_mutexattr_init(&attr)) != EOK)
            return -1;
        err = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
        for (int i = 0; !err && i < NETD_SLOTS; i++) {
            tcp_watch[i].fd = udp_watch[i].fd = -1;
            for (int j = 0; j < IOSERV_NOTIFY_COUNT; j++)
                tcp_watch[i].lists[j].hold = udp_watch[i].lists[j].hold =
                    netd_arm_hold;
            err = pthread_mutex_init(&tcp_watch[i].pin, &attr);
            if (!err)
                err = pthread_mutex_init(&udp_watch[i].pin, &attr);
        }
        pthread_mutexattr_destroy(&attr);
        if (err) {
            fprintf(stderr, "lkl-netd: initialize slot mutex: %s\n",
                    strerror(err));
            return -1;
        }
        netd_watch_kick = kick >= 0 ? (int) kick : -1;
        err = rtmux_lkl_prio_create(&tid, NULL, netd_watcher, NULL);
        if (err == EOK)
            err = rtmux_lkl_prio_create(&tid, NULL, netd_parker, NULL);

        if (err != EOK) {
            fprintf(stderr, "lkl-netd: watcher thread: %s\n", strerror(err));
            return -1;
        }
    }
    fprintf(stderr, "lkl-netd: serving /net\n");
    return rtmux_lkl_dispatch_serve(dpp, "lkl-netd");
}

static int delegate_virtio_mmio_device(pid_t pid,
                                       uint32_t device_id,
                                       const char *label,
                                       bool *out_iommu_stream)
{
    struct virtio_mmio_message msg;
    int fd;
    int rc;

    if (out_iommu_stream)
        *out_iommu_stream = false;
    /* ipc-send: lkl-netd -> virtio-mmio */
    fd = open(VIRTIO_MMIO_SERVICE_PATH, O_RDWR);
    if (fd == -1) {
        fprintf(stderr, "lkl-netd: open %s: %s\n", VIRTIO_MMIO_SERVICE_PATH,
                strerror(errno));
        return -1;
    }
    memset(&msg, 0, sizeof(msg));
    msg.msg_hdr.i.type = _IO_MSG;
    msg.msg_hdr.i.combine_len = sizeof(msg);
    msg.msg_hdr.i.protocol = _IOMSG_VIRTIO_MMIO;
    msg.msg_hdr.i.subtype = IOM_VIRTIO_MMIO_DELEGATE;
    msg.msg.delegate.device_id = device_id;
    msg.msg.delegate.max_handles = VIRTIO_MMIO_CAND_MAX;
    msg.msg.delegate.pid = pid;
    /* ipc-send: lkl-netd -> virtio-mmio */
    rc = msg_send(fd, &msg, sizeof(msg), &msg, sizeof(msg));
    close(fd);
    if (rc == -1) {
        fprintf(stderr, "lkl-netd: delegate %s to pid %d: %s\n", label,
                (int) pid, strerror(errno));
        return -1;
    }
    if (msg.rep_hdr.reply_status != EOK) {
        errno = (int) msg.rep_hdr.reply_status;
        fprintf(stderr, "lkl-netd: delegate %s to pid %d: %s\n", label,
                (int) pid, strerror(errno));
        return -1;
    }

    /* The count indexes handles[] below; reject one past it, as the query in
     * lkl/virtio.c does.
     */
    if (msg.rep_hdr.reply_count == 0 ||
        msg.rep_hdr.reply_count > VIRTIO_MMIO_CAND_MAX) {
        errno = ENODEV;
        fprintf(stderr, "lkl-netd: no %s device to delegate\n", label);
        return -1;
    }
    if (out_iommu_stream) {
        for (uint32_t i = 0; i < msg.rep_hdr.reply_count; i++) {
            if (msg.handles[i].reserved != RTMUX_RESOURCE_IOMMU_STREAM_NONE)
                *out_iommu_stream = true;
        }
    }
    return 0;
}

static int request_virtio_mmio_delegation(pid_t pid)
{
    bool needs_iommu = false;

    if (delegate_virtio_mmio_device(pid, VIRTIO_ID_NET, "virtio-mmio net",
                                    &needs_iommu) == -1)
        return -1;
    if (needs_iommu &&
        delegate_virtio_mmio_device(pid, RTMUX_DEVICE_RISCV_IOMMU,
                                    "system IOMMU", NULL) == -1)
        return -1;
    return 0;
}

static int wait_child(pid_t pid)
{
    int status;

    while (waitpid(pid, &status, 0) == -1) {
        if (errno != EINTR)
            return EXIT_FAILURE;
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return EXIT_FAILURE;
}

/* A leading --notify-retries=N: how often a notify checks a slot again that
 * changed under it (see NETD_NOTIFY_RETRIES), 0 to run every arm on the last
 * attempt (the lkl-netd-poll-spent mode). It is taken off argv, and the
 * delegating parent passes it on to the child it serves from.
 *
 * Returns false for a value that is not a number up to 1000.
 */
#define NETD_RETRIES_FLAG "--notify-retries="
static char netd_retries_flag[sizeof(NETD_RETRIES_FLAG) + 4];

static bool take_retries_flag(int *argc, char ***argv)
{
    while (*argc > 1 && !strncmp((*argv)[1], NETD_RETRIES_FLAG,
                                 sizeof(NETD_RETRIES_FLAG) - 1)) {
        const char *value = (*argv)[1] + sizeof(NETD_RETRIES_FLAG) - 1;
        char *end;
        unsigned long n = strtoul(value, &end, 10);

        if (end == value || *end != '\0' || n > 1000)
            return false;
        netd_notify_retries = (unsigned) n;
        snprintf(netd_retries_flag, sizeof netd_retries_flag, "%s%lu",
                 NETD_RETRIES_FLAG, n);
        (*argv)[1] = (*argv)[0];
        ++*argv;
        --*argc;
    }
    return true;
}

static int delegate_netd_child(const char *child_arg)
{
    char *child_argv[5];
    int nargs = 0;
    pid_t pid;
    int rc;

    child_argv[nargs++] = "lkl-netd";
    if (netd_retries_flag[0])
        child_argv[nargs++] = netd_retries_flag;
    child_argv[nargs++] = "--delegated-virtio";
    child_argv[nargs++] = (char *) child_arg;
    child_argv[nargs] = NULL;

    rc = posix_spawn(&pid, "/sbin/lkl-netd", NULL, NULL, child_argv, environ);
    if (rc != EOK) {
        fprintf(stderr, "lkl-netd: spawn delegated child: %s\n", strerror(rc));
        return EXIT_FAILURE;
    }
    if (request_virtio_mmio_delegation(pid) == -1) {
        (void) kill(pid, SIGKILL);
        (void) wait_child(pid);
        return EXIT_FAILURE;
    }
    return wait_child(pid);
}

int main(int argc, char **argv)
{
    struct lkl_netdev_args args;
    struct lkl_netdev *nd;
    int id;
    int ret;
    bool boot_only = false;
    bool crash = false;
    bool serve_files = false;
    bool delegated_child = false;
    int argi = 1;

    if (!take_retries_flag(&argc, &argv)) {
        fprintf(stderr, "lkl-netd: " NETD_RETRIES_FLAG "N takes 0 to 1000\n");
        return EXIT_FAILURE;
    }
    rtmux_lkl_domain_init();
    rtmux_lkl_pi_mutex_reinit(&netd_watch_lock);

    /* Public entry points: each re-execs a --delegated-virtio child that owns
     * the MMIO handoff, then serves. --serve-net{,-crash-on-ping} take the
     * clean name, but the boot-only/crash-after-start delegators keep the
     * --delegate- prefix on purpose: the bare --boot-only / --crash-after-start
     * names are the direct, non-delegated path parsed below, which the
     * lkl-netd-direct-denied regress relies on. Don't "unify" the names.
     */
    if (argc == 2 && !strcmp(argv[1], "--serve-net"))
        return delegate_netd_child("--serve-net");
    if (argc == 2 && !strcmp(argv[1], "--serve-net-crash-on-ping"))
        return delegate_netd_child("--serve-net-crash-on-ping");
    if (argc == 2 && !strcmp(argv[1], "--delegate-crash-after-start"))
        return delegate_netd_child("--crash-after-start");
    if (argc == 2 && !strcmp(argv[1], "--delegate-boot-only"))
        return delegate_netd_child("--boot-only");

    if (argc > 1 && !strcmp(argv[1], "--delegated-virtio")) {
        delegated_child = true;
        argi = 2;
    }

    if (argc == argi + 1 && !strcmp(argv[argi], "--serve-net"))
        serve_files = true;
    else if (argc == argi + 1 &&
             !strcmp(argv[argi], "--serve-net-crash-on-ping")) {
        serve_files = true;
        crash_on_ping = true;
    } else if (argc == argi + 1 && !strcmp(argv[argi], "--crash-after-start"))
        crash = true;
    else if (argc == argi + 1 && !strcmp(argv[argi], "--boot-only"))
        boot_only = true;
    else if (argc > argi) {
        fprintf(stderr, "usage: lkl-netd [" NETD_RETRIES_FLAG
                        "N] "
                        "[--serve-net|--serve-net-crash-on-ping|--boot-only|"
                        "--crash-after-start|--delegate-crash-after-start|"
                        "--delegate-boot-only]\n");
        return EXIT_FAILURE;
    }
    if (delegated_child)
        rtmux_lkl_netdev_set_delegated_mmio(true);

    rtmux_lkl_status("lkl-netd: init\n");
    ret = lkl_init(&lkl_host_ops);
    if (ret < 0) {
        fprintf(stderr, "lkl-netd: lkl_init: %s\n", lkl_strerror(ret));
        return EXIT_FAILURE;
    }

    if (boot_only) {
        ret = start_lkl_stack();
        lkl_cleanup();
        return ret == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    rtmux_lkl_status("lkl-netd: netdev\n");
    nd = rtmux_lkl_netdev_create();
    if (!nd) {
        fputs("lkl-netd: could not create RTMux netdev backend\n", stderr);
        lkl_cleanup();
        return EXIT_FAILURE;
    }

    memset(&args, 0, sizeof(args));
    rtmux_lkl_status("lkl-netd: virtio-net add\n");
    id = lkl_netdev_add(nd, &args);
    if (id < 0) {
        fprintf(stderr, "lkl-netd: lkl_netdev_add: %s\n", lkl_strerror(id));
        rtmux_lkl_netdev_destroy(nd);
        lkl_cleanup();
        return EXIT_FAILURE;
    }
    nd = NULL; /* lkl_netdev_remove(id) now owns the backend free path. */
    if (start_lkl_stack() < 0) {
        lkl_netdev_remove(id);
        lkl_cleanup();
        return EXIT_FAILURE;
    }
    ret = configure_net(id);
    if (ret < 0) {
        lkl_netdev_remove(id);
        lkl_cleanup();
        return EXIT_FAILURE;
    }

    /* All virtio-net MMIO is mapped and the stack is up; seal physical-mapping
     * rights so a later bug in request handling cannot reach new device
     * registers. DMA buffers are MAP_ANON and stay allowed. Irreversible.
     */
    if (rtmux_phys_contain() != EOK) {
        fprintf(stderr, "lkl-netd: rtmux_phys_contain: %s\n", strerror(errno));
        lkl_netdev_remove(id);
        lkl_cleanup();
        return EXIT_FAILURE;
    }
    if (crash)
        crash_after_start();
    if (serve_files)
        return serve_net() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;

    /* Bring-up smoke only: the Linux stack and QEMU packet backend are up. */
    rtmux_lkl_status(
        "lkl-netd: bring-up smoke OK (stack and packet backend)\n");
    rtmux_lkl_status("lkl-netd: export surface:\n");
    for (size_t i = 0; i < sizeof(exports) / sizeof(exports[0]); i++)
        puts(exports[i]);
    lkl_netdev_remove(id);
    lkl_cleanup();
    return EXIT_SUCCESS;
}
