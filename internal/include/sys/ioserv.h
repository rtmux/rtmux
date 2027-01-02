/*
 * RTMux userspace I/O service interface.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _SYS_IOSERV_H
#define _SYS_IOSERV_H

#ifndef IOSERV_HANDLE_T
#define IOSERV_HANDLE_T void
#endif

#ifndef IOSERV_OCB_T
#define IOSERV_OCB_T void
#endif

#include <sys/dispatch.h>
#include <sys/rtmux-core.h>
#include <stdint.h>
#include <stddef.h>

typedef enum ioserv_reply_status {
    IOSERV_REPLY_OK = 0,
    IOSERV_REPLY_DENIED,
    IOSERV_REPLY_UNAVAILABLE,
    IOSERV_REPLY_TIMEOUT,
    IOSERV_REPLY_BAD_REQUEST,
    IOSERV_REPLY_IO_FAILURE,
    IOSERV_REPLY_FAULTED,
    IOSERV_REPLY_BUSY,
} ioserv_reply_status_t;

typedef struct ioserv_reply_counters {
    uint64_t sends;
    uint64_t receives;
    uint64_t denied_sends;
    uint64_t timeouts;
    uint64_t queue_full;
    uint64_t max_depth;
    uint64_t disconnects; /* client-disconnect notices handled */
} ioserv_reply_counters_t;

int ioserv_attach(dispatch_t *dpp,
                      ioserv_attr_t *attr,
                      const char *path,
                      enum _file_type file_type,
                      unsigned flags,
                      const ioserv_connect_ops_t *connect_ops,
                      const ioserv_ops_t *io_ops,
                      IOSERV_HANDLE_T *handle);
int ioserv_detach(dispatch_t *dpp, int id, unsigned flags);
ioserv_context_t *ioserv_context_alloc(dispatch_t *dpp);
void ioserv_context_free(ioserv_context_t *ctp);
ioserv_context_t *ioserv_block(ioserv_context_t *ctp);
void ioserv_unblock(ioserv_context_t *ctp);
int ioserv_handler(ioserv_context_t *ctp);
int ioserv_open_bind(ioserv_context_t *ctp,
                         IOSERV_OCB_T *ocb,
                         const ioserv_ops_t *io_ops);
int ioserv_msg_again(ioserv_context_t *ctp, int rcvid);
int ioserv_msgread(ioserv_context_t *ctp,
                       void *msg,
                       int nbytes,
                       int offset);
int ioserv_msgreadv(ioserv_context_t *ctp,
                        struct iovec *rmsg,
                        int rparts,
                        int offset);
int ioserv_msgwrite(ioserv_context_t *ctp,
                        const void *msg,
                        int nbytes,
                        int offset);
int ioserv_msgwritev(ioserv_context_t *ctp,
                         const struct iovec *smsg,
                         int sparts,
                         int offset);
int ioserv_devino(int id, dev_t *pdevno, ino_t *pino);
/* The credentials of the client of ctp, as connect_client_info_r reports them
 * but with an errno to answer the request with: the kernel returns it negated,
 * which a handler's return would take for a count of reply parts.
 */
static inline int ioserv_client_info(ioserv_context_t *ctp,
                                     struct _client_info *info,
                                     int ngroups)
{
    return -connect_client_info_r(ctp->info.scoid, info, ngroups);
}

/* Add to the want of ioserv_check_perm to check the real ids. */
#define IOSERV_PERM_REALIDS 0x100u
int ioserv_check_perm(ioserv_context_t *ctp,
                      mode_t mode,
                      uid_t uid,
                      gid_t gid,
                      unsigned want);
void *ioserv_ocb(ioserv_context_t *ctp, struct _msg_info *info);
/* The functions (*funcs) and ocb (*ocb) of the binding info names, from one
 * lookup: 0, or -1 if there is none. Nothing keeps the ocb once the lookup
 * returns: a caller that is not handling a message on that binding, such as one
 * that works on a descriptor a request names, must exclude the binding's close
 * by a lock of its own while it uses the ocb. Not exported by libc.so: roottask
 * links libc.a.
 */
int ioserv_binding_find(struct _msg_info *info,
                        const ioserv_ops_t **funcs,
                        void **ocb);
const ioserv_ops_t *ioserv_binding_funcs(ioserv_context_t *ctp,
                                                 struct _msg_info *info);
int ioserv_unbind(struct _msg_info *rep);
ioserv_reply_status_t ioserv_reply_status_from_errno(int error);
const char *ioserv_reply_status_name(ioserv_reply_status_t status);
void ioserv_reply_counters_record_receive(uint64_t queue_depth);
void ioserv_reply_counters_record_disconnect(void);
void ioserv_reply_counters_record(int error, uint64_t queue_depth);
void ioserv_reply_counters_snapshot(ioserv_reply_counters_t *out);
int ioserv_reply_counters_format(char *buf, size_t size);

/* The counters ioserv_reply_counters_format prints, one line each: the name
 * shown and the field of ioserv_reply_counters_t. The text, the arguments that
 * print it and its longest size all come from this list.
 */
#define IOSERV_REPLY_COUNTERS(X) \
    X(ioserv_sends, sends)       \
    X(ioserv_receives, receives) \
    X(ioserv_denied_sends, denied_sends) \
    X(ioserv_timeouts, timeouts) \
    X(ioserv_queue_full, queue_full) \
    X(ioserv_max_depth, max_depth)
#define IOSERV_COUNTER_LINE(name, field) #name " %llu\n"
#define IOSERV_COUNTER_ONE(name, field) +1
#define IOSERV_COUNTER_ARG(name, field) , (unsigned long long) c.field
#define IOSERV_REPLY_COUNTERS_FMT IOSERV_REPLY_COUNTERS(IOSERV_COUNTER_LINE)

/* The most characters the text takes, with every counter at 20 digits (a %llu
 * is 4 characters of the format), and not counting the NUL.
 */
#define IOSERV_REPLY_COUNTERS_MAX                  \
    (sizeof(IOSERV_REPLY_COUNTERS_FMT) - 1 +       \
     (0 IOSERV_REPLY_COUNTERS(IOSERV_COUNTER_ONE)) * 16)

/* Readiness notification lists for an _IO_NOTIFY handler (poll and select).
 * A service keeps an array of IOSERV_NOTIFY_COUNT lists per object, one per
 * condition, and serializes every call on it with its own lock. Each list holds
 * one node per waiting client thread and open: a node is allocated when armed
 * with the client's event and a threshold, and freed when it is delivered by
 * ioserv_notify_trigger, disarmed by the client's next pass, or its open
 * closes.
 */
#define IOSERV_NOTIFY_INPUT 0 /* _NOTIFY_COND_INPUT */
#define IOSERV_NOTIFY_OUTPUT 1 /* _NOTIFY_COND_OUTPUT */
#define IOSERV_NOTIFY_OBAND 2 /* _NOTIFY_COND_OBAND */
#define IOSERV_NOTIFY_COUNT 3

typedef struct ioserv_notify_event {
    struct ioserv_notify_event *next;
    int rcvid;
    int scoid;
    int coid;
    int cnt;        /* units that must be available to deliver it */
    unsigned flags; /* _NOTIFY_COND_EXTEN when the client asked for POLL* */
    int prio;       /* the client's priority when it armed */
    struct sigevent event;
} ioserv_notify_event_t;

typedef struct ioserv_notify {
    int cnt; /* lowest armed threshold on the list; INT_MAX when none */
    ioserv_notify_event_t *list;
    /* Told of each node as it is armed or re-armed (held), and as it is freed
     * or before a re-arm changes it (not held); NULL for none. A re-arm tells
     * the new node before the old one.
     */
    void (*hold)(const ioserv_notify_event_t *event, int held);
} ioserv_notify_t;

/* Empty all IOSERV_NOTIFY_COUNT lists of nop, with no hold hook. */
void ioserv_notify_init(ioserv_notify_t *nop);

/* Answer an _IO_NOTIFY. trig holds the _NOTIFY_COND_* conditions satisfied
 * now, hup the POLLHUP/POLLERR codes to report regardless of the request, and
 * notifycnts[i] the threshold list i is armed with (NULL: one unit each). The
 * reply carries what is satisfied; a condition arm with nothing satisfied
 * records the client's event and returns EAGAIN. Only recording an arm
 * allocates, so only an arm can fail with ENOMEM; the poll pass and a ready
 * reply always succeed.
 */
int ioserv_notify(ioserv_context_t *ctp,
                  io_notify_t *msg,
                  ioserv_notify_t *nop,
                  unsigned trig,
                  unsigned hup,
                  const int *notifycnts);

/* Answer an _IO_NOTIFY for an object whose reads and writes never wait:
 * input and output are satisfied at once and nothing is armed. hup holds the
 * POLLHUP/POLLERR codes to report regardless of the request.
 */
int ioserv_notify_ready(ioserv_context_t *ctp, io_notify_t *msg, unsigned hup);

/* cnt units are now available on condition index: deliver and disarm every
 * node on that list armed with a threshold of at most cnt. Cheap when nothing
 * waits, so callers need not check first.
 */
void ioserv_notify_trigger(ioserv_notify_t *nop, int cnt, int index);

/* True when a node on list index waits for no more than cnt units. A zeroed
 * array of lists is valid and empty, so a static one needs no initializer.
 */
static inline int ioserv_notify_armed(const ioserv_notify_t *nop,
                                      int index,
                                      int cnt)
{
    return nop[index].list && nop[index].cnt <= cnt;
}

/* Free the nodes of the open ctp names (scoid and coid), or of every open when
 * ctp is NULL.
 */
void ioserv_notify_remove(const ioserv_context_t *ctp, ioserv_notify_t *nop);

/* The caller's own nodes, those of ctp's client thread on ctp's open: which of
 * the lists hold one (bit i for list i), and free those on the lists a request
 * with flags names, as ioserv_notify reads them.
 */
unsigned ioserv_notify_mine(const ioserv_context_t *ctp,
                            const ioserv_notify_t *nop);
void ioserv_notify_cancel(const ioserv_context_t *ctp,
                          ioserv_notify_t *nop,
                          unsigned flags);

#endif /* _SYS_IOSERV_H */
