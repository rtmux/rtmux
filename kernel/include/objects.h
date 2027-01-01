/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _KERNEL_OBJECTS_H
#define _KERNEL_OBJECTS_H

#include <sys/resource.h>
#include <sys/types.h>
#include <sys/fault.h>
#include <kdebug.h>
#include <sys/debug.h>
#include <stdatomic.h>
#include <stdbool.h>
#include "memclass.h"
#include "macros.h"
#ifdef KERNEL_INTERNAL

/* lock.h uses S-mode per-CPU state; only the gated struct bodies need it. */
#include "lock.h" /* kspinlock_t for per-object lock fields */
#include "rcu.h"  /* struct rcu_head for connect_t */
#include <cap-table.h>
#endif
#include <posix-types.h>


/** Forward declarations of structure types. */
typedef struct channel_entry channel_t;
typedef struct mm_as address_t;
typedef struct debug_entry debug_t;
typedef struct process_entry process_t;
typedef struct limits_entry limits_t;
typedef struct timer_entry ktimer_t;
typedef struct session_entry session_t;
typedef struct dispatch_entry kdispatch_t;
typedef struct thread_entry thread_t;
typedef struct thread_entry vthread_t; /* Same as thread_t, but smaller */
typedef struct notification_entry notification_t;
typedef struct syncevent_entry sync_event_t;
typedef struct sync_entry ksync_t;
typedef struct turnstile_entry turnstile_t;
struct robust_hold;

/* Opaque wait-queue key of a sync object (the user sync_t's VA; bit 0 reserved
 * for process-shared keys). Only hashed and compared, never dereferenced. See
 * docs/pshared-sync-design.md.
 */
typedef uintptr_t sync_key_t;
typedef struct interrupt_entry interrupt_t;
typedef struct interrupt_level intr_level_t;
typedef struct breakpt_entry breakpoint_t;

/* Path namespace object types */
typedef struct node_entry node_t;
typedef union path_object path_object_t;

/* Kernel-call argument union */
typedef union kcall_args kcall_args_t;

/* Short message size (at least 16 bytes) and the iov_t counts cached by the
 * message pass code, sized to match that buffer in the thread args union.
 */
#ifndef _SHORT_MSG_LEN
#define _SHORT_MSG_LEN 256
#endif

#ifndef _NUM_CACHED_SEND_IOV
#define _NUM_CACHED_SEND_IOV (_SHORT_MSG_LEN / (sizeof(iov_t)))
#endif

#ifndef _NUM_CACHED_REPLY_IOV
#define _NUM_CACHED_REPLY_IOV (_SHORT_MSG_LEN / (sizeof(iov_t)))
#endif

#define RTMUX_PROCESS_ENDPOINT_CAP_SLOTS 128

#include "channel-gate.h"

#define THREAD_DESTROY_CLAIM_ACTIVE 1U
#define THREAD_DESTROY_CLAIM_RESERVED_BASE 2U

/* Types (used by notification_t, thread_t, vthread_t, connect_t, channel_t) */
enum {
    TYPE_THREAD,
    TYPE_NOTIFICATION,
    TYPE_VTHREAD = 3,
    TYPE_CONNECTION,
    TYPE_CHANNEL,
    TYPE_VNOTIFICATION,
    TYPE_SYNCEVENT,
    TYPE_TURNSTILE,
    TYPE_SEND_LOAN,
    TYPE_FORWARDED_LOAN,
    TYPE_TYPE_MASK = 0x0f,
    TYPE_FLAG_FIRST = 0x10
};

#define TYPE_MASK(t) ((t) & TYPE_TYPE_MASK)

typedef struct vector_entry {
    uint16_t nentries;
    uint16_t nfree;
    void *free;
    void **vector;
#if defined(CONFIG_LOCK_DEBUG) && defined(KERNEL_INTERNAL)
    /* The lock every vector_add, vector_rem and vector_flag of this vector
     * holds, checked by them; NULL for a vector with another scheme
     * (interrupt_vector, process_vector, ...). Set with vector_set_lock.
     */
    const kspinlock_t *lock;
#endif
} vector_t;

/* A list node and list header for use with the LINK3_* macros. */
typedef struct link3_node {
    struct link3_node *next, **prev;
} LINK3_NODE;

typedef struct link3_hdr {
    LINK3_NODE *head, *tail;
} LINK3_HDR;


/* Common head of every pril-linked struct, so they share one layout. */
#define PRIL_ENTRY_FIELDS              \
    union {                            \
        struct pril_entry *pril;       \
        thread_t *thread;              \
        notification_t *notification;  \
        sync_event_t *sev;             \
    } next;                            \
    union {                            \
        struct pril_entry *prio_tail;  \
        struct pril_entry **pril;      \
        thread_t **thread;             \
        notification_t **notification; \
        sync_event_t **sev;            \
    } prev;                            \
    uint8_t type;                      \
    uint8_t priority;

typedef struct pril_entry {
    PRIL_ENTRY_FIELDS
} pril_t;

typedef struct {
    pril_t *data;
} pril_head_t;



/* Kernel-private struct bodies (KERNEL_INTERNAL). Roottask sees only incomplete
 * types: these objects live in the PTE_U=0 kernel heap, so a roottask deref is
 * a compile error by design. State roottask needs belongs in root_process_t
 * (servers/roottask/include/root-process.h).
 */
#ifdef KERNEL_INTERNAL

typedef struct credential_entry {
    struct credential_entry *next;

    /* Shared refcount. Owner lock: cred_slock; mutate via cred_set. (The one
     * unlocked bump at roottask install is single-threaded early boot.)
     */
    uint32_t links;

    /* Aligned as root_proc_info_t has it, so memcpy moves it by words. */
    struct _cred_info info __attribute__((aligned(8)));
} credential_t;

typedef struct process_entry {
    process_t *next;
    pid_t pid;
    uint32_t flags;
    uint64_t priv_caps;
    rtmux_cap_table_t endpoint_caps;
    rtmux_cap_slot_t endpoint_cap_slots[RTMUX_PROCESS_ENDPOINT_CAP_SLOTS];
    address_t *memory;
    uintptr_t boundary_addr;
    vector_t chancons; /* Channels and non-fd connect vector. */

    /* Counts the last client drops of connections in chancons whose channel
     * asked for no disconnect notice. connect_reclaim_dead scans for them until
     * a pass over every slot, begun after the latest it knew of (reclaim_pass),
     * has found no more to take: it then records that count in reclaim_idle.
     * reclaim_at, reclaim_cover, reclaim_pass and reclaim_idle are under
     * vec_slock (reclaim_idle is also read without it).
     */
    unsigned reclaim_gen;
    unsigned reclaim_idle;
    unsigned reclaim_pass;
    unsigned reclaim_at;
    unsigned reclaim_cover;
    vector_t fdcons; /* Fd connection vector. */
    debug_t *debugger;

    /* Debug detaches under way (kext_debug_detach); an attach is refused with
     * EBUSY while one is. One that left a kill to its caller stays under way
     * until the process is gone. Owner lock: vec_slock.
     */
    unsigned debug_detaching;
    struct _process_local_storage *pls;
    volatile uint64_t running_time;

    /* Written under the child locks, always with a release store. A reader that
     * holds those locks may load it plainly; one that does not (the process
     * query) loads it with acquire, so a reparent's earlier flag changes are
     * seen first. The diagnostic readers in trace and debug code load it
     * plainly and accept a stale answer.
     */
    struct process_entry *parent;
    vector_t threads;
    vector_t timers;
    credential_t *cred;
    limits_t *limits;
    ktimer_t *alarm;
    void (*canstub)(void);
    process_t *child;
    process_t *sibling;
    thread_t *join_queue;
    kdispatch_t *default_dpp;
    uint32_t num_active_threads;
    uint32_t num_processes; /* # of processes created */
    /* Reaps of its threads under way: counted when a thread leaves the thread
     * vector, uncounted once its soul is freed, which can wait for a grace
     * period in thread_reap_poll. The last thread out sets reap_last_out, and
     * the reap that brings the count to 0 notifies roottask, which frees the
     * process: no thread of it is freed after that.
     */
    unsigned reap_inflight;
    bool reap_last_out;
    channel_t *death_chp;
    channel_t *sys_chp; /* system channel for notification delivery */
    uintptr_t initial_sp;
    uintptr_t initial_ip; /* set by loader before SPAWN_DONE */
    uintptr_t base_addr;
    struct loader_context *lcp;
    struct procfs_ocb *ocb_list;
    struct kdebug_entry kdebug;
    thread_t *valid_thp;

    /* A thread issuing THREADS_HOLD on itself replaces the previous owner.
     * Reaping the owner or releasing the hold with THREADS_CONT clears it.
     * ONE_THREAD_CONT can leave other peers held, so it keeps the owner.
     *
     * Only the owner may resume on a debugger release (detach or run) to take
     * SIGCONT during a job stop. Protected by thread_stop_slock.
     */
    thread_t *hold_owner;

    /* The exit function a thread created with none returns to: the first one a
     * thread of this image created for itself named (libc's pthread exit
     * trampoline, given with its system thread), a code address of the image
     * that lives as long as the image, unlike a sibling's TLS. Set once, under
     * vec_slock, by thread_create; cleared by the exec commit, while no other
     * thread can be made, for the new image.
     */
    void (*thread_exitfunc)(void *status);

    /* The thread that called exec while its swap is under way (set by the begin
     * step, cleared by the commit, by a failed begin step or when the thread
     * dies), compared and never dereferenced: it tells a retry of the begin
     * step from a second exec of another thread, and while it is set
     * thread_create refuses a new thread. exec_shell is the pid of that exec's
     * loader shell, which names the exec itself (a pid is not reused soon: it
     * carries a generation, unlike an rcvid, whose connection and thread slots
     * are): a late failure of an exec whose caller died must not clear the mark
     * of a later exec by a thread that took the caller's slot. Guarded by
     * vec_slock.
     */
    thread_t *exec_thp;
    pid_t exec_shell;
    uint64_t start_time;
    uint64_t kids_running_time;
    uint64_t kids_system_time;
    uint64_t max_cpu_time; /* in nano-seconds */
    /* User time (running_time) when RLIMIT_CPU fired, plus one so that 0 means
     * it has not; what is billed after is the kill.
     */
    uint64_t cpu_limit_utime;
    uint32_t seq;

    /* Lifetime pins for process_t pointers promoted from process_rcu lookups.
     * The destroy path removes the process from process_vector, drains
     * process_rcu, then waits for this counter before freeing process-owned
     * vectors/credentials/object pools.
     */
    volatile unsigned pin_count;

    /* Threads of other processes that run in this address space (as_prp == this
     * process, process != this process). Each linked thread holds one pin_count
     * reference, but the pin count is not the list length: kcalls that promote
     * an RCU lookup pin the process too. as_borrow_closed is set once, when
     * teardown releases the borrowers, and refuses every later borrow, so the
     * list stays empty from then until mdestroy. Both fields are guarded by
     * thread_as_slock (kernel/thread/lifecycle.c).
     */
    thread_t *as_borrowers;
    bool as_borrow_closed;

    /* Creates admitted under vec_slock, charged against RLIMIT_NTHR until
     * counted active or rolled back.
     */
    uint32_t pending_thread_creates;
    ulong_t rlimit_vals_soft[RLIM_NLIMITS];
    ulong_t rlimit_vals_hard[RLIM_NLIMITS];

    /* Open-connection count. Owner lock: this process's vec_slock (16-bit, so
     * no sub-word AMO; locked rather than atomic). Bumped at connect_attach,
     * dropped via process_nfds_dec_locked.
     */
    uint16_t nfds;
    uint8_t terming_priority;
    uint8_t process_priority;
    siginfo_t fault_siginfo;

    /* Roottask's queries of this process still open (kext_query_object, until
     * kext_query_object_done), of which several threads can have one each.
     * Atomic, without a lock: every process lock roottask takes makes one.
     * kext_process_destroy answers EAGAIN until the last is done.
     */
    uint32_t querying;

    /* Set under process_vector_slock by the one kext_process_destroy that owns
     * the teardown; a concurrent destroy of the same pid sees it and backs off.
     */
    bool destroying;

    /* Set under process_vector_slock by kext_reparent while it moves this
     * process between child lists; kext_process_destroy answers EAGAIN until it
     * clears, as it does for querying.
     */
    bool reparenting;

    /* LOCK_CLASS_PROCVEC: serializes mutations of the per-process vectors
     * (fdcons, chancons) against lookups. Never nested under cop->lock or
     * chp->lock.
     */
    kspinlock_t vec_slock;

    /* Interrupt entries this process attached, linked through
     * interrupt_soul_t.proc_next under vec_slock, so thread teardown releases
     * them without walking the global interrupt_vector.
     */
    interrupt_t *interrupts;
} process_t;

#endif /* KERNEL_INTERNAL — close credential_t / process_t gate */

/* Channel descriptor */
#ifdef KERNEL_INTERNAL
typedef struct channel_entry {
    channel_t *next;
    int32_t chid;
    uint8_t type;
    uint8_t zero;
    uint16_t flags; /* RTMUX_CHF_* */
    process_t *process;
    bool bulk_destroy;        /* privileged teardown owns the service channel */
    unsigned vthread_retries; /* service drain restart watchdog */
    thread_t *destroyer; /* thread that began ChannelDestroy; only it resumes
                          * a flagged channel on a KCALL_RESTART'd call
                          */
    pril_head_t send_queue;
    pril_head_t ordinary_loans;
    pril_head_t forwarded_loans;
    thread_t *receive_queue;
    thread_t *reply_queue;
    mode_t mode; /* permissions */
    bool destroying;

    /* LOCK_CLASS_CHANNEL: protects flags/process/chid/destroying and the
     * send/receive/reply queues. An acquirer keeps chp alive with a connobj_rcu
     * read section (_channel_destroy synchronizes before freeing). chp->lock <
     * cop->lock by rank; drop it before force_ready / ready / block (SCHED
     * ranks below CHANNEL).
     */
    kspinlock_t lock;

    /* Notifications queued on send_queue by other processes' sends, under lock.
     * A send that would queue a new one past CHANNEL_FOREIGN_NOTIFICATIONS_MAX
     * fails with EAGAIN. That bounds only the foreign entries in the
     * same-priority walk a REPLACE or IF_UNIQUE send makes under lock; sends by
     * the channel's own process, sigevent notifications, kernel notifications
     * and send-blocked threads are not counted here (docs/rt-budgets.md).
     */
    uint16_t foreign_notifications;

    /* Matches at work on this channel (msg_channel_match in fastmsg.c), which a
     * destroy lets finish before it frees the channel. A match can wait out a
     * grace period (a sender's wake that frees its connection), and the hart
     * counts as quiescent while it waits, so its read section alone would not
     * keep the channel allocated. Taken under lock while !destroying, so none
     * is taken once a destroy has begun (channel_match_pin_locked).
     */
    unsigned match_pins;
} channel_t;

/* Pin chp for a match, with chp->lock held; false once a destroy has begun. */
static inline bool channel_match_pin_locked(channel_t *chp)
{
    if (chp->destroying)
        return false;
    __atomic_add_fetch(&chp->match_pins, 1, __ATOMIC_RELAXED);
    return true;
}

static inline void channel_match_unpin(channel_t *chp)
{
    __atomic_sub_fetch(&chp->match_pins, 1, __ATOMIC_RELEASE);
}

struct global_msg_entry {
    struct global_msg_entry *next;
    unsigned priority;
    size_t size;
};

typedef struct connect_entry connect_t;
typedef struct channel_gbl_entry {
    channel_t ch;                  /* basic channel_entry */
    struct sigevent event;         /* the event to be sent for notification */
    size_t buffer_size;            /* size of kernel buffer */
    unsigned max_num_buffer;       /* maximum number of buffer allowed */
    struct _cred_info cred;        /* credential */
    void *free;                    /* free buffer list */
    struct global_msg_entry *tail; /* points to the tail of the queue */
    connect_t *cons; /* connection list for cleanup when channel is destroyed */

    /* The creating process (full pid, generation included). Only it, or a
     * holder of RTMUX_PRIV_CAP_IPC, may destroy the channel; its exit destroys
     * whatever it left (global_channels_reap). Set before publish, then const.
     */
    pid_t creator;

    /* The process whose destroy kcall claimed the channel, under
     * global_channel_slock. The creator's exit takes over a claim of its own,
     * whose thread is gone by then; a claim of another process's is left to
     * that destroyer.
     */
    pid_t destroyer_pid;

    /* Capability gate: 0 for a public channel (connect by chid alone allowed),
     * otherwise the gating cap id minted over this channel in the creator's
     * endpoint_caps at RTMUX_FLG_CHF_CAP_GATED create time. A connect is
     * admitted only if the caller holds a live cap naming this channel object.
     */
    rtmux_cap_t required_cap;

    /* Gate holders, under channel_gate_slock: the pids of the processes that
     * were given a cap over this channel (the creator, then every receiver of a
     * transferred one), so destroy revokes in those tables and not in every
     * process. gate_overflow is set once more distinct live holders than fit
     * have been seen; destroy then falls back to revoking in every table.
     * gate_open is cleared when destroy takes its snapshot of the record.
     */
    pid_t gate_holders[GLOBAL_CHANNEL_GATE_HOLDERS];
    uint8_t gate_nholders;
    bool gate_overflow;
    bool gate_open;
} global_channel_t;

typedef struct connect_entry {
    connect_t *next;
    uint16_t scoid;
    int16_t infoscoid;
    uint8_t type;

    /* Set under the remote IPC service's lock by the detach of this network
     * connection before it drains the server's reply waits; a forward that
     * queues itself on the service after that ends its own wait
     * (remote_ipc_send_on).
     */
    uint8_t net_detached;
    uint16_t flags; /* COF_* */
    /* Non-zero while holding one notification_souls reservation for the
     * disconnect notice (RTMUX_FLG_CHF_DISCONNECT channels). Sits in the
     * padding before "process".
     */
    uint8_t nresv;

    /* Set by the one free of a server connection (connect_reap_claim). */
    uint8_t reaped;
    process_t *process;
    channel_t *channel;

    /* Atomic refcount shared across the send/reply/channel/detach paths (no
     * single natural lock). Mutate via atomic_add_value or connect_links_drop
     * (globals.h), NOT under cop->lock; on a drop old==0 is a fatal underflow.
     */
    uint32_t links;
    uint32_t rights;
    rtmux_cap_t cap;
    union {
        struct {
            uint32_t nd;
            pid_t pid;
            uint32_t chid;
            uint32_t coid;
            uint32_t seq;
            connect_t *cop;
            connect_t *next;
        } lcl;
        struct {
            credential_t *cred;
            uint32_t nd;
            pid_t pid;
            pid_t sid;
            uint32_t flags; /* RTMUX_CI_* */
            uint32_t coid;

            /* The service registration the connection was attached under
             * (remote_ipc.gen), 0 if none: only it is told of the detach.
             */
            uint32_t sgen;
            uint64_t key; /* msg_key_data word for its rcvids */
        } remote;
    } un;

    /* The link that names this connection while it is on a master's VCONNECT
     * chain or on a global channel's cons list (LINK2), so it comes off without
     * a walk under the lock. Set only on those two lists.
     */
    connect_t **prev;

    /* LOCK_CLASS_CONNECT, taken after chp->lock: covers "flags", the
     * "next"/"prev" VCONNECT chain, and reads of process/channel that could
     * race with destroy. Not "links", which is atomic.
     */
    kspinlock_t lock;

    /* A reaped connection whose grace period outlasted connect_reclaim_dead's
     * wait: the record rcu_sched_defer queues for a later one.
     */
    struct rcu_head rcu;
} connect_t;

#endif /* KERNEL_INTERNAL — close channel_t / connect_t / global_channel_t \
        * gate                                                               \
        */

#ifdef KERNEL_INTERNAL
typedef struct remote_ipc_state {
    process_t *prp;
    channel_t *chp;
    uint32_t gen; /* counts registrations, never 0; under vthread_slock */
} remote_ipc_state_t;


typedef struct notification_entry {
    PRIL_ENTRY_FIELDS
    bool terminal_signal;
    bool foreign; /* counted in its channel's foreign_notifications */
    int8_t code;
    uintptr_t value;
    intptr_t id; /* scoid if TYPE_NOTIFICATION */

    struct _msg_info origin; /* TYPE_VNOTIFICATION only */
    unsigned count;
    uint64_t gen; /* an unblock notification's request; see req_gen */
    pril_t send_loan;
} notification_t;

/* Sporadic scheduling: one replenishment per schedinfo, used in a list */
typedef struct _ss_replenish {
    struct _ss_replenish *next; /* Next item to replenish */
    thread_t *thp;              /* Thread to replenish */
    uint64_t amount;            /* Amount to replenish by (nsec) */
    uint64_t repl_time;         /* When to replenish this item (nsec) */
} sched_replenish_t;

/* Per-thread sporadic state */
typedef struct _ss_schedinfo {
    uint8_t low_priority;
    uint8_t org_priority; /* 0 if not dropped, pre-drop priority otherwise */
    uint8_t sched_locked; /* set while the caller holds the dispatch lock */
    uint16_t max_repl;    /* Maximum number of replenishments */
    uint16_t repl_count;  /* Number of replenishments performed */
    uint64_t repl_period; /* Period of the replenishments (nsec) */
    uint64_t init_budget; /* Initial budget for the thread (nsec) */
    uint64_t curr_budget; /* Current budget for the thread (nsec) */
    uint64_t activation_time; /* When this thread was "activated" */
    uint64_t consumed;        /* Amount consumed on this run */
    struct _ss_replenish replenishment;
} sched_info_t;

#endif /* KERNEL_INTERNAL — close remote_ipc_state_t / notification_t / \
          sched_info_t gate */

typedef uint32_t int_fl_t;

#ifdef KERNEL_INTERNAL
typedef struct thread_entry { /* Also used for vthread_entry */
    PRIL_ENTRY_FIELDS uint8_t real_priority;
    uint8_t policy;
    uint8_t state;
    uint32_t reserved_word;
    uint32_t runcpu;
    int_fl_t internal_flags;
    uint64_t timestamp_last_block; /* set to copy of snap_time() anytime this
                                    * thread blocks. not valid if state is
                                    * STATE_READY or STATE_RUNNING
                                    */
    process_t *as_prp;
    atomic_uint async_flags;
    kdispatch_t *dpp;
    uint32_t timeout_flags;
    uint32_t flags;
    uint32_t sched_flags; /* for aps scheduling */
    int32_t syscall;
    process_t *process;
    uint32_t tid;
    kdispatch_t *orig_dpp; /* after being a guest of another aps partition, it's
                            returned here
                            */
    union {
        struct _ss_schedinfo *ss_info;
        uint32_t rr_ticks;
    } schedinfo;
    union {
        struct { /* type = thread_t */
            struct _thread_local_storage *tls;
            void *stackaddr;
            size_t stacksize;
        } lcl;
        struct {            /* type = vthread_t */
            uint32_t srcnd; /* remote view of this node (Overlays
                               thread_local_storage pointer)
                               */
            /* This send's coid as the service made it (args.ms.coid is the
             * described remote one) and identity (that call's req_gen): a
             * detach goes by the coid, send_detach_recheck by both.
             */
            uint32_t coid;
            uint64_t send_gen;
            uint32_t vtid; /* virtual thread id (index in thread_vector) */
            unsigned deferred_status; /* vthreads have no register frame */
        } remote;
    } un;
    thread_t *client; /* the client that the server thread works on behalf */
    void *blocked_on; /* blocked wait object */
    thread_t
        *short_msg_source; /* special return can outlive a scheduler wait */
    atomic_uint
        sync_owner_flags; /* contended/robust ownership, closed at exit */
    _Atomic sync_key_t
        sync_wait_key; /* zero once the waker has unlinked this wait */
    turnstile_t *blocked_on_turnstile; /* PI/PC wait-chain object, not
                                        * blocked_on channel state
                                        */
    thread_t *ts_bound_next; /* link in blocked_on_turnstile's bound list */
    /* Set only across publication of a real thread on an inheriting remote
     * service channel. See thread_send_publish for the two writer locks.
     */
    channel_t *publishing_send;
    pril_t send_loan;
    pril_head_t owned_turnstiles; /* highest inherited mutex priority first */
    /* Robust mutexes this thread holds (under sync_pi_slock), and one spare
     * record kept so a lock after an unlock does not allocate. Only the thread
     * itself touches the spare. See kernel/sync/wait.c.
     */
    struct robust_hold *robust_held;
    struct robust_hold *robust_spare;

    /* One idle turnstile kept for this thread's next contended PI lock, so that
     * a condvar wait can reserve it before it gives the mutex up: the reacquire
     * on wake then cannot fail for want of memory. Only the thread itself
     * touches it. See kernel/sync/wait.c.
     */
    turnstile_t *ts_spare;
    unsigned robust_nheld; /* length of robust_held (under sync_pi_slock) */
    thread_t *restart;

    /* Resume points of the stepped xfer_iov_sum() (a send checks two arrays).
     * With xcur they live from a KCALL_RESTART to the entry it leads to:
     * xfer_resume is that call's number plus one, or 0; xfer_resume_sp the
     * caller's sp (a signal handler's same call is on a deeper frame).
     * xfer_begin_call() drops them at any other kernel entry.
     */
    struct xfer_iov_scan {
        const iov_t *vector;
        uint32_t parts, done;
        size_t bytes;
    } scan[2];
    uintptr_t xfer_resume_sp;
    uint16_t xfer_resume;

    /* When the step of this kernel entry ends (xfer_piece_done), or 0 while no
     * stepped transfer has looked at the clock in it: the scans and the copy of
     * one entry share one budget.
     */
    uint64_t xfer_deadline;

    /* Arguments of a blocked thread, read from other threads' context */
    union {
        struct {             /* Used by send/read/write for general messages */
            iov_t *rmsg;     /* Must be 1st arg */
            int32_t rparts;  /* Must be 2nd arg */
            uint32_t coid;   /* Must be 3rd arg */
            uint32_t msglen; /* Must be 4th arg */
            uint32_t dstmsglen; /* Must be 5th arg */
            thread_t *server; /* the thread in server to serve this msg. Must be
                                6th arg
                                */
            uint32_t srcmsglen;
            iov_t *smsg;
            int32_t sparts;
            thread_t *dthp; /* Dest thread for message restarts */
            iov_t siov[_NUM_CACHED_SEND_IOV];
            iov_t riov[_NUM_CACHED_REPLY_IOV];
        } ms;

        struct {                /* Used by send for short messages */
            iov_t *rmsg;        /* Must be 1st arg */
            int32_t rparts;     /* Must be 2nd arg */
            uint32_t coid;      /* Must be 3rd arg */
            uint32_t msglen;    /* Must be 4th arg */
            uint32_t dstmsglen; /* Must be 5th arg */
            thread_t *server; /* the thread in server to serve this msg. Must be
                                6th arg
                                */
            void *fill[4];
            uint8_t buff[_SHORT_MSG_LEN];
            iov_t riov[_NUM_CACHED_REPLY_IOV];
        } msbuff;

        struct { /* Used by nano_specret for get rcvinfo && short messages */
            iov_t *rmsg;    /* Must be 1st arg */
            int32_t rparts; /* Must be 2nd arg */
            struct _msg_info *info;
            thread_t *thp;
            connect_t *cop;
            uintptr_t value;
            intptr_t id;
            int8_t code;
            struct _msg_info origin; /* deferred notification copyout */
        } ri;

        struct { /* Used by ksys_timer_timeout (nanosleep only) */
            struct _itimer left;
            uint64_t *timeptr;
            uint32_t spare;
        } to;
        struct { /* Used by ksys_thread_join */
            void **statusptr;
            void *status;
        } jo;
        struct { /* Used while acquiring a mutex or waiting on a condvar */
            sync_t *mutex;
            long incr; /* saved sync_t.count (same type) */
        } mu;
        struct { /* Used to hold stuff during thread creation */
            void *arg;
            const struct _thread_attr *attr;
            void (*exitfunc)(void *status);
            const struct _thread_attr *real_attr;

            /* The creator lent its priority for the wait in thread_create;
             * thread_specret ends the loan once it has woken the creator.
             */
            int creation_loan;

            /* The creator has been woken, and the explicit policy is still to
             * be set: thread_specret gave its hart up on a contended claim
             * (sched_set_claim) and goes on there when it runs again.
             */
            bool sched_pending;

            /* Caller's attr, copied at create. Like the rest of wa it lives in
             * the args union and is valid only until thread_specret finishes;
             * the new thread does not run other kcalls before that.
             */
            struct _thread_attr kattr;
        } wa;

    } args;
    uint32_t runmask;
    uint32_t default_runmask;
    char *name;
    uint64_t key; /* msg_key_data word; 0 = unset, never verifies */
    /* Procfs reads a running peer. Copy only public identifiers while the
     * caller still owns the wait object. blocked_on changes type at wake.
     */
    __typeof__(((debug_thread_t *) 0)->blocked.connect) debug_connect;
    pthread_t debug_join_tid;
    uintptr_t debug_sync_mutex;
    void *status;

    /* Request identity (kernel/ipc/message-core.c). req_gen names the request
     * this thread last sent. rcv_key is what this thread last received as a
     * server: an rcvid and the request behind it, in one word.
     */
    uint64_t req_gen;
    uint64_t rcv_key;
#define SIZEOF_VTHREAD offsetof(struct thread_entry, timeout)
    /* Items below are not needed for type=vthread_t */
    ktimer_t *timeout;
    thread_t *join;
    uint64_t start_time;
    FPU_REGISTERS *fpudata;
    volatile unsigned ticker_using;
    unsigned timer_target_count; /* active process timers, under wheel lock */
    volatile uint64_t running_time;

    /* Ready-queue linkage, under sched_slock via LINK3_*. Kept apart from the
     * PRIL head (sync_slock wait lists) so the two protocols never write the
     * same bytes.
     */
    LINK3_NODE link3_link;
    struct cpu_thread_entry cpu; /* Must be just before 'reg' field. */
    CPU_REGISTERS reg;

    /* Set by kernel_exit; trap entry reads them at sscratch (&thp->reg) +
     * FRAME_SIZE + N, so they must directly follow reg.
     */
    struct {
        uint64_t kernel_sp; /* per-CPU kernel stack top */
        uint64_t kernel_tp; /* per-CPU cpupage pointer (tp in S-mode) */
    } trap_aux;

    /* Single-owner claim of thread_destroy(), so at most one caller reaches
     * vector_rem(&prp->threads, tid). 0 at thread_create; thread_destroy()
     * CASes 0 to THREAD_DESTROY_CLAIM_ACTIVE, or a dead join/detach under
     * vec_slock reserves THREAD_DESTROY_CLAIM_RESERVED_BASE + cpu for
     * thread_destroy() on that CPU. A failed CAS bails; deferred returns store
     * 0 to release; the committed path holds it through object_free().
     */
    volatile unsigned destroy_claim;

    /* One scheduling change at a time (sched_set_claim): held while a change of
     * policy or parameters runs, closed for good by thread_destroy before its
     * sporadic cleanup (sched_set_final).
     */
    volatile unsigned sched_setting;

    /* Lifetime pins for pointers promoted from tthread_rcu read sections, taken
     * only while RCU or a lock still keeps the thread from recycling. Destroy
     * unlinks, drains tthread_rcu, then waits for 0 before object_free().
     */
    volatile unsigned pin_count;

    /* Link on as_prp->as_borrowers while as_prp is another process's address
     * space; as_borrow_pprev is NULL while unlinked. Guarded by
     * thread_as_slock.
     */
    thread_t *as_borrow_next;
    thread_t **as_borrow_pprev;

    /* a0..a5 captured at every kcall entry; KCALL_RESTART restores them before
     * rewinding to the ecall, since SETKSTATUS may have overwritten a0.
     */
    uint64_t kcall_c_args[6];

    /* PRIO_PROTECT bookkeeping: the unordered multiset of held ceilings and its
     * cached maximum, recomputed on each release. Past HELD_CEILING_MAX holds,
     * held_ceiling_saturated latches and the floor stays high until zero holds
     * (over-elevates, never under-protects).
     *
     * This and the fields below are appended at the tail: earlier fields (args,
     * kcall_c_args, SIZEOF_VTHREAD) sit at offsets other code depends on.
     */
    uint8_t held_ceilings[HELD_CEILING_MAX];
    unsigned held_ceiling_n; /* wide enough that no realizable nesting wraps */
    uint8_t held_ceiling_floor;
    bool held_ceiling_saturated;

    /* A ConnectDetach of this thread stopped at a checkpoint: the connection,
     * the id it was given, the coid whose slot it has hidden (vector_hide) and
     * alone may free, and the thread and virtual thread its wakes go on from,
     * stored as it stops; for a network connection also the server thread its
     * drain of reply waiters goes on from, the lowest priority it has ended
     * there and whether it has begun (detach_drain). detach_cop is NULL when
     * there is none. A thread killed or cancelled first finishes the detach, in
     * its special return (connect_detach_complete).
     */
    connect_t *detach_cop;
    uint64_t detach_handle;
    uint32_t detach_coid;
    uint16_t detach_tid;
    uint16_t detach_vtid;
    uint16_t detach_rtid;
    uint8_t detach_prio;
    bool detach_drain;

    /* The coid context this thread's send looked up, SEND_COID_LOOKED with it,
     * stored under vec_slock by the lookup and taken back once the wait is
     * published. A ConnectDetach of that coid whose wakes find it there adds
     * SEND_COID_DETACHED, and the send then ends itself (send_detach_recheck).
     */
    uint64_t send_coid;
#define SEND_COID_LOOKED ((uint64_t) 1 << 62)
#define SEND_COID_DETACHED ((uint64_t) 1 << 63)

    /* Priority loans (docs/pi-pc-design.md); thp->priority is the max of these
     * and real_priority. Plain words, so the IPC fast path lends lock-free.
     * msg_loan: the request or notification being served, or a waiting
     * creator's priority (packing in <thread-prio.h>). pend_loan: the highest
     * send queued on the channel served, packed with thread_last_chid. pi_loan:
     * cached PI/ceiling walk, under sync_pi_slock.
     *
     * Only <thread-prio.h> and kernel/sync/wait.c write these and real_priority
     * (scripts/check-prio-writes.sh).
     */
    uint64_t msg_loan;
    uint64_t pend_loan;
    uint8_t pi_loan;

    /* A hart's deferred-settle list (thread_prio_defer_settle): the link, the
     * link that points at this one (list head or previous next, NULL when on no
     * list) so a thread can unlink itself in constant time, and how many
     * settles of it are queued or being made and not finished. All under
     * prio_defer_slock but the count, which changes by atomic adds: a wake
     * reads it without the lock (thread_note_wakeup), and a settle drops it
     * once finished without taking the lock again. A word, for the adds.
     */
    thread_t *prio_defer_next;
    thread_t **prio_defer_pprev;
    unsigned prio_defer_owed;

    /* A reap queued for thread_reap_poll and its grace period. Written by the
     * reaper before the push and by the poll after the take.
     */
    thread_t *reap_next;
    struct rcu_head *reap_deferred;
    uint64_t reap_harts;
    uint32_t reap_goal;

    /* timestamp_last_block the stall detector last reported (0 = never);
     * written only by its scan on the boot hart.
     */
    uint64_t stall_reported_ts;

    /* Resume cursor of a bounded msg_readv / msg_writev transfer: per side an
     * entry index and byte offset. Valid while armed, only for the transfer
     * that saved it; dropped with the iov scan state.
     */
    struct xfer_cursor {
        thread_t *sthp, *dthp;
        const void *smsg, *rmsg; /* the vectors the transfer was started on */
        int32_t sparts, rparts;
        size_t soff0, doff0; /* and the offsets the call asked for */
        uint32_t msglen;
        uint32_t sidx, didx;
        size_t soff, doff;
        bool armed;
    } xcur;

    /* Wakeups so far (thread_note_wakeup); read during a wait, it names that
     * wait: the same value later means no wake since.
     */
    uint32_t wake_seq;

    /* The open lockless wait (NANOSLEEP / INTR): thread_wake_token of its
     * wake_seq and kind, or 0. No lock decides who wakes such a wait, so each
     * waker must claim the token (thread_wake_claim); exactly one wins, and one
     * that saw another kind or an earlier wait loses. thread_wake_open opens
     * it, thread_note_wakeup closes it.
     */
    uint64_t wake_token;

    /* The priority list this thread is queued on while READY (DISPATCH_LINK_*),
     * under that run queue's lock; its priority may differ meanwhile.
     */
    uint8_t qprio;

    /* A long send the msg copier delivers (kernel/ipc/fastmsg.c), this thread
     * being the receiver or the sender (MSG_COPY_SENDER). Under msg_copy_slock.
     * Both endpoints stay claimed (MSG_DELIVERY) for the whole job, which keeps
     * them allocated. state is cleared at thread_recycle_reset and job end.
     */
    struct msg_copy_job {
        thread_t *next, **pprev; /* receiver: its priority bucket */
        thread_t *peer;          /* the other endpoint */
        connect_t *cop;          /* receiver: the sender's connection */
        channel_t *chp;          /* receiver: pinned (match_pins) */
        struct xfer_cursor cur;  /* receiver: the cursor between steps */
        uint8_t prio;            /* receiver: the job's priority */
        uint8_t state;           /* 0 or MSG_COPY_* (fastmsg.c) */
        uint8_t urgent;          /* receiver: a wake waits on it */
    } copy_job;

#ifdef CONFIG_DEBUG_DISPATCH_OWNER
    /* Dispatch-owner tripwire (kernel/debug/dispatch-owner.c): 1 + owning hart
     * or 0 (CAS by that hart), and the last dispatch and wakeups for the
     * report. Real threads only: a vthread soul ends before these.
     */
    struct {
        uint32_t oncpu;
        uint8_t run_cpu;
        void *run_ra;
        uint64_t run_t;
        struct {
            uint8_t cpu, state;
            void *ra;
            uint64_t t;
        } wake[2]; /* the last two wakeups, newest first */
    } dbg_owner;
#endif
} thread_t;

/* Read and count thp->wake_seq. */
static inline uint32_t thread_wake_seq(const thread_t *thp)
{
    return __atomic_load_n(&thp->wake_seq, __ATOMIC_ACQUIRE);
}

/* The lockless waits: who publishes STATE_NANOSLEEP and STATE_INTR. */
enum thread_wait_kind {
    THREAD_WAIT_SLEEP = 1, /* ksys_timer_timeout's sleep, STATE_NANOSLEEP */
    THREAD_WAIT_INTR,      /* interrupt_wait, STATE_INTR */
    THREAD_WAIT_COPIER,    /* the msg copier's park, STATE_INTR */
};

/* The wake_token of wait seq of kind, never 0. */
static inline uint64_t thread_wake_token(uint32_t seq,
                                         enum thread_wait_kind kind)
{
    return (uint64_t) seq << 32 | (uint32_t) kind;
}

/* An async flag (RTMUX_ATF_*, core/macros.h): a settle of the thread's priority
 * is still queued on some hart's list (thread_prio_defer_settle), or being
 * made, as it is woken; kernel_exit makes it before the thread resumes
 * (thread_prio_settle_own).
 */
#define RTMUX_ATF_PRIO_SETTLE 0x00000080U

static inline void thread_note_wakeup(thread_t *thp)
{
    /* Close the wait before the count moves, and move the count before the
     * state leaves the wait: a waker that reads the new count and old state
     * finds no token, so cannot ready the thread twice. The release orders the
     * close before the count.
     */
    __atomic_store_n(&thp->wake_token, 0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&thp->wake_seq, 1, __ATOMIC_ACQ_REL);

    /* A departed loan's settle still queued, or being made on another hart: the
     * thread makes it itself before it returns to user mode, rather than run at
     * the lent priority until that hart gets to it.
     */
    if (__atomic_load_n(&thp->prio_defer_owed, __ATOMIC_ACQUIRE))
        atomic_fetch_or_explicit(&thp->async_flags, RTMUX_ATF_PRIO_SETTLE,
                                 memory_order_release);
}

/* The thread enters a lockless wait of kind: let one waker claim it. Called by
 * the thread itself, still running, before it publishes the wait state; the
 * release orders its running state before the token, and the fence the token
 * before that state store.
 */
static inline void thread_wake_open(thread_t *thp, enum thread_wait_kind kind)
{
    __atomic_store_n(&thp->wake_token,
                     thread_wake_token(thread_wake_seq(thp), kind),
                     __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* Claim the right to end thp's lockless wait seq of kind. The token reads (seq,
 * kind) only while that wait is open and unclaimed, so a waker holding an older
 * sequence or another kind can neither win nor disturb a later claim. Exactly
 * one waker of a wait gets true. The fence orders the caller's earlier reads
 * before the claim.
 */
static inline bool thread_wake_claim(thread_t *thp,
                                     uint32_t seq,
                                     enum thread_wait_kind kind)
{
    uint64_t open = thread_wake_token(seq, kind);

    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_compare_exchange_n(&thp->wake_token, &open, 0, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

/* thread_wake_claim() for a waker going by thp's state: claim only if thp reads
 * as state after wait seq is seen open. A state read earlier may be left from
 * the previous wait, and a claim then would strand a thread no one readies. The
 * first fence orders a caller's earlier state read before the token read.
 */
static inline bool thread_wake_claim_blocked(thread_t *thp,
                                             uint32_t seq,
                                             uint8_t state,
                                             enum thread_wait_kind kind)
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&thp->wake_token, __ATOMIC_ACQUIRE) ==
               thread_wake_token(seq, kind) &&
           __atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) == state &&
           thread_wake_claim(thp, seq, kind);
}

/* True once wait seq of thp is closed and thp has not moved past it: a waker
 * that saw thp blocked in it and failed to claim it may then leave thp to the
 * one that did, or to the wake under way. Read after the state the caller goes
 * by (an acquire load), so that a wait opened before that state was published
 * is not missed.
 */
static inline bool thread_wake_taken(const thread_t *thp, uint32_t seq)
{
    return __atomic_load_n(&thp->wake_token, __ATOMIC_ACQUIRE) == 0 &&
           thread_wake_seq(thp) == seq;
}

/* container_of() from &thp->link3_link to thp; NULL for NULL. */
static inline thread_t *link3_to_thread(LINK3_NODE *node)
{
    return node ? (thread_t *) ((char *) node -
                                __builtin_offsetof(thread_t, link3_link))
                : (thread_t *) 0;
}

#endif /* KERNEL_INTERNAL — close thread_t gate */

#ifdef KERNEL_INTERNAL
typedef struct syncevent_entry {
    PRIL_ENTRY_FIELDS uint8_t subtype;
    uint8_t reserved;
    union {
        int clockid;
        struct {
            process_t *process;
            uint32_t tid;
            struct sigevent event;
        } ev;
    } un;
} sync_event_t;

typedef struct sync_entry {
    ksync_t *next;
    path_object_t *obj;
    paddr_t addr;
    pril_head_t waiting;
} ksync_t;


typedef struct timer_entry {
    struct timer_link {
        ktimer_t *next;
        ktimer_t *prev;
    } link;
    struct timer_queue *queue;
    thread_t *thread;

    /* Periods timer_rearm skipped for a timer far behind. 64 bits so an add
     * never needs a retry loop to saturate; timer_info clamps it to the 32 bits
     * it reports.
     */
    uint64_t overruns;

    /* A thread's timeout timer (timeout_start) is armed for one wait of its
     * thread: wait_seq is that wait's wake_seq, set with wait_bound when it is
     * armed. Its fire is delivered after the wheel lock is dropped, by when the
     * wait may have ended and the thread be in a later one; the fire then ends
     * nothing. User timers leave wait_bound clear.
     */
    uint32_t wait_seq;
    uint8_t wait_bound;

    /* Non-zero when this timer holds one notification_souls reservation for its
     * SIGEV_NOTIFICATION delivery (object_reserve at create, object_unreserve
     * at destroy). Drives allocation-free timer-expiry delivery.
     */
    uint8_t nresv;
    uint8_t clockid;
    uint8_t flags;

    /* Set under the wheel lock when a user timer is destroyed (timer_retire):
     * an activation then leaves it off the wheel.
     */
    uint8_t destroyed;

    /* References to a user timer: one for its slot in prp->timers, one for each
     * call (settime, info, destroy, the thread-exit walk) that found it there
     * and is using it. Taken under prp->vec_slock with the lookup, so a destroy
     * cannot free the timer between the lookup and the reference; the last
     * timer_put frees it.
     */
    uint32_t refs;
    struct sigevent event;
    struct _itimer itime;

    /* LOCK_CLASS_TIMER, taken before timer_wheel_slock: covers
     * flags/itime/event/thread/clockid (overruns is atomic). timer_rearm and
     * timer_retire write flags and itime under the wheel lock alone, so read
     * those under the wheel lock too.
     */
    kspinlock_t lock;
} ktimer_t;

/* Keep sizeof a power of 2 (32 bytes) for indexing speed */
struct interrupt_level {
    struct interrupt_entry *queue;
    struct intrinfo_entry *info;
    signed short cascade_level;
    unsigned short config;
    unsigned short level_base;
    unsigned short mask_count;
    uint64_t reserved;
};

/* interrupt_t.kind: which attach made the entry, so the trap delivers it.
 * THREAD (interrupt_attach_thread) wakes "thread" inline; EVENT
 * (__interrupt_attach_event) calls sigevent_deliver_inline(&event, NULL);
 * HANDLER (kernel-internal only) runs a callback in trap context.
 */
enum interrupt_kind {
    INTR_KIND_THREAD = 0,
    INTR_KIND_EVENT = 1,
    INTR_KIND_HANDLER = 2,
};

struct interrupt_entry {
    interrupt_t *next;
    thread_t *thread;
    const struct sigevent *(*handler)(void *area, int id);
    void *area;
    unsigned flags;
    unsigned level;
    unsigned mask_count;
    int id;
    uint64_t fire_count; /* total fires since interrupt_attach */
    struct cpu_intrsave cpu;

    /* "event" is used by INTR_KIND_EVENT only (zeroed otherwise) */
    struct sigevent event;
    uint8_t kind;

    /* Non-zero while holding one notification_souls reservation for
     * allocation-free delivery from the trap handler.
     */
    uint8_t nresv;

    /* Pinned hart, 0xFF = broadcast; mirrored in plic_owner_hart[]. Set under
     * intr_attach_slock between interrupt_attach_commit and the unmask.
     */
    uint8_t owner_hart;
};

/* An interrupt_t soul: the entry, then its process_t.interrupts link (kept out
 * of the entry so the query copy-out layout holds). proc_pprev is NULL once
 * claimed off the list for release.
 */
typedef struct interrupt_soul {
    interrupt_t entry;
    interrupt_t *proc_next;
    interrupt_t **proc_pprev;
} interrupt_soul_t;

#define INTR_SOUL(itp) ((interrupt_soul_t *) (void *) (itp))

#endif /* KERNEL_INTERNAL — close sync_event_t / ksync_t / ktimer_t / \
          interrupt_entry gate */

/* _QUERY_INTERRUPT copy-out, one layout shared with roottask /proc readers.
 * "info" holds the entry's scalar fields copied one by one; embedding the
 * larger kernel struct would move pid, tid, vector and event.
 */
struct interrupt_entry_pub {
    void *next;   /* not filled in; reads as NULL */
    void *thread; /* not filled in; reads as NULL */
    const struct sigevent *(*handler)(void *area, int id);
    void *area;
    unsigned flags;
    unsigned level;
    unsigned mask_count;
    int id;
    uint64_t fire_count;
    struct cpu_intrsave cpu;
};

struct interrupt_query_entry {
    struct interrupt_entry_pub info;
    pid_t pid;
    int tid;
    unsigned vector;
    struct sigevent event;
};

#ifdef KERNEL_INTERNAL
typedef struct dispatch_entry {
    kdispatch_t *next; /* per-CPU runqueue state */
    kdispatch_t **prev;
    int id; /* Dispatch grou id */
    /* Per-CPU LOCK_CLASS_SCHED lock. Local mutations take only their own;
     * cross-CPU operations take the target's, several in ascending hart order
     * (lock_debug orders same-class instances by address, which matches).
     */
    kspinlock_t lock;
    LINK3_HDR ready[NUM_PRI]; /* priority runqueue arrays */
#if NUM_PRI <= 8
    uint8_t lo;
#elif NUM_PRI <= 8 * 8
    uint8_t hi;
    uint8_t lo[(NUM_PRI + 7) / 8];
#elif NUM_PRI <= 8 * 8 * 8
    uint8_t hi;
    uint8_t mid[(NUM_PRI + (8 * 8 - 1)) / (8 * 8)];
    uint8_t lo[(NUM_PRI + (8 * 8 - 1)) / (8 * 8)][8];
#else
#error NUM_PRI too high
#endif

    /* Steal hints, written under lock and read lock-free by the steal scans
     * (DISPATCH_HINT_* in core/macros.h): a superset of the harts some queued
     * thread may run on, the highest queue priority, and an enqueue count.
     */
    uint8_t steal_hipri;
    uint32_t steal_harts;
    uint64_t steal_seq; /* 64 bits: never wraps back onto a record */
} kdispatch_t;          /* per-CPU runqueue */
#endif                  /* KERNEL_INTERNAL — kdispatch_t body */


typedef struct session_entry {
    uint32_t links;
    pid_t leader;
    pid_t pgrp;
    int fd;
    /* Owned by roottask, protected by its terminal binding lock. */
    pid_t tty_server;
    bool tty_changing;
    bool tty_waiter;
    bool tty_dead; /* the leader has ended: no terminal is bound any more */
    uid_t tty_uid; /* the user fd's terminal was given to */
    struct session_entry *tty_next;
} session_t;


typedef struct soul_entry {
    void *next;
    int32_t type;    /* Type of soul */
    uint32_t total;  /* Total allocated (free or in use). */
    uint32_t used;   /* Number in use. */
    uint32_t size;   /* Size of object in the list. */
    uint32_t newmin; /* Current min needed. */
    uint32_t min;    /* Lowest min allowed. */
    uint32_t highwater;

    /* Free souls held back for allocation-free realtime delivery: object_alloc
     * keeps (total - used) > reserved, object_alloc_reserved may dip below.
     * Under soul_slock.
     */
    uint32_t reserved;
    uint16_t counter;
    uint8_t align; /* Alignement requirement on soul */
    uint8_t flags; /* Soul flags */
} soul_t;


#ifdef KERNEL_INTERNAL
typedef struct limits_entry {
    struct limits_entry *next;

    /* Shared per-uid refcount. Owner lock: limits_slock, because the last drop
     * must unlink from limits_list under that same lock (so it is locked, not
     * atomic, even though it would fit an AMO).
     */
    uint32_t links;
    uint32_t uid;
    uint32_t max[LIMITS_NUM];
    uint32_t cur[LIMITS_NUM];
} limits_t;

struct fault_handlers {
    void (*fault)(thread_t *thp, CPU_REGISTERS *regs, unsigned flags);
    void (*restart)(thread_t *thp, CPU_REGISTERS *regs);
};

typedef struct breakpt_entry {
    breakpoint_t *next;
    debug_break_t brk;
    unsigned planted;
#ifdef CPU_DEBUG_BRKPT
    struct cpu_debug_brkpt {
        CPU_DEBUG_BRKPT
    } cpu;
#endif
} breakpoint_t;

typedef struct debug_entry {
    process_t *process;
    unsigned flags;
    int what;
    int why;
    fltset_t faults;
    int tid; /* current tid */
    breakpoint_t *brk;
    breakpoint_t *skip_brk; /* Skip this breakpoint if not null */
#ifdef CPU_DEBUG
    struct cpu_debug {
        CPU_DEBUG
    } cpu;
#endif
} debug_t;

struct fault_info {
    process_t *prp;
    uintptr_t vaddr;
    unsigned sigcode;
    struct cpu_fault_info cpu;
};
#endif /* KERNEL_INTERNAL — close limits_t / breakpoint_t / debug_t gate */

/* Roottask's struct fault_info (prp as void *), which the kernel sees as
 * fault_info_shared and asserts against its own; check-kcall-layouts compares
 * the built kernel and roottask.
 */
#ifdef KERNEL_INTERNAL
#define FAULT_INFO_SHARED fault_info_shared
#else
#define FAULT_INFO_SHARED fault_info
#endif
struct FAULT_INFO_SHARED {
    void *prp;
    uintptr_t vaddr;
    unsigned sigcode;
    struct cpu_fault_info cpu;
};
#undef FAULT_INFO_SHARED
#ifdef KERNEL_INTERNAL
#define FAULT_INFO_SAME(m)                                  \
    (__builtin_offsetof(struct fault_info, m) ==            \
         __builtin_offsetof(struct fault_info_shared, m) && \
     sizeof(((struct fault_info *) 0)->m) ==                \
         sizeof(((struct fault_info_shared *) 0)->m))
_Static_assert(sizeof(struct fault_info) == sizeof(struct fault_info_shared) &&
                   FAULT_INFO_SAME(prp) && FAULT_INFO_SAME(vaddr) &&
                   FAULT_INFO_SAME(sigcode) && FAULT_INFO_SAME(cpu),
               "struct fault_info differs between the kernel and roottask");
#undef FAULT_INFO_SAME
#endif

#endif /* _KERNEL_OBJECTS_H */
