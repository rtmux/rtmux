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

/* lock.h is kernel-only: kspinlock_t uses S-mode infrastructure (get_cpunum and
 * per-CPU state) that U-mode roottask cannot reach. lock.h is only needed for
 * the struct bodies below (which are themselves KERNEL_INTERNAL-gated), so the
 * include sits under the same gate.
 */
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

/* Opaque identity token for a sync object's wait queue. Today it is the user
 * sync_t's virtual address; process-shared syncs will key on a physical address
 * instead (bit 0 reserved as the shared discriminator). It is only ever hashed
 * and compared, never dereferenced. See docs/pshared-sync-design.md.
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

/* This will define the size of a short message. It should be at least 16 bytes
 * as this is aways available in the thread args union.
 */
#ifndef _SHORT_MSG_LEN
#define _SHORT_MSG_LEN 256
#endif

/* This defines the number of incoming send and reply iov_t cached by the
 * message pass code. This should be the same size as the SHORT_MSG_LEN buffer.
 */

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

/* a list node and list header for use with the LINK4_* macros. */
typedef LINK3_NODE LINK4_NODE;

typedef struct link4_hdr {
    LINK4_NODE *head, *tail;
    int count;
} LINK4_HDR;


/* Macro to define the fields needed for the pril routines - done this way so
 * that all the structures that use them always have the same layout at the
 * begining.
 */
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

struct pril_update {
    struct pril_update *next;
    struct pril_update *prev;
    pril_t *pril;
};

typedef struct {
    pril_t *data;
} pril_head_t;



/* KERNEL-PRIVATE STRUCT BODIES
 *
 * The bodies below are gated behind KERNEL_INTERNAL. Kernel sources
 * (kernel/Makefile defines -DKERNEL_INTERNAL) get the full struct definitions
 * and can dereference fields freely.
 *
 * Roottask (and any other user-mode consumer) does NOT define KERNEL_INTERNAL —
 * it sees only the typedef pointer-to-incomplete (the "typedef struct foo
 * *Foo;" declarations near the top of this file). Any attempt by roottask code
 * to dereference a "process_t *" / "thread_t *" / "channel_t *" / etc. is a
 * compile error, by design: those pointers come from the kernel via
 * query_object and similar kernel extensions and refer to kernel-heap memory
 * that U-mode roottask cannot read (heap is PTE_U=0).
 *
 * Any field roottask genuinely needs to read or write must move to a public,
 * roottask-owned home (typically root_process_t in
 * servers/roottask/include/root-process.h, allocated in roottask's user VA).
 */
#ifdef KERNEL_INTERNAL

typedef struct credential_entry {
    struct credential_entry *next;

    /* Shared refcount. Owner lock: cred_slock; mutate via cred_set. (The one
     * unlocked bump at roottask install is single-threaded early boot.)
     */
    uint32_t links;
    struct _cred_info info;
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
    volatile uint64_t system_time;

    /* The roottask-side process mux-lock pointer used to live here as "struct
     * proc_mux_lock *lock". It is purely roottask bookkeeping (the kernel never
     * observed it beyond a NULL-on-destroy assertion) and now lives in
     * root_process_t.lock — see servers/roottask/include/root-process.h.
     * Written under the child locks, always with a release store. A reader that
     * holds those locks may load it plainly; one that does not (the process
     * query) loads it with acquire, so a reparent's earlier flag changes are
     * seen first. The diagnostic readers in trace and debug code load it
     * plainly and accept a stale answer.
     */
    struct process_entry *parent;
    vector_t threads;
    vector_t timers;

    /* "pgrp", "session", "siginfo" were POSIX policy fields that the kernel had
     * no business knowing about. They have moved to "root_process_t"
     * (roottask-side) — see servers/roottask/include/root-process.h. The kernel
     * does NOT touch sessions or process groups any more; "_client_info.sid" /
     * "BKGND_PGRP" were dropped from the ABI for the same reason
     * (connect.c::ksys_connect_client_info).
     */
    credential_t *cred;
    limits_t *limits;
    ktimer_t *alarm;
    void (*canstub)(void);
    process_t *child;
    process_t *sibling;
    thread_t *join_queue;
    kdispatch_t *default_dpp;

    /* "uint32_t umask" was here — moved to root_process_t.umask. Kernel never
     * read it beyond inheritance (now done roottask-side in process_create
     * wrapper) and the nano_debug snapshot.
     */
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
    /* The fields root, cwd, events, wap, and debug_waiting used to live here.
     * They were never read or written by the kernel — pure roottask- side
     * per-process state — and have been moved into roottask's own
     * root_process_t (see servers/roottask/include/root-process.h). Removing
     * them from process_t is part of the heap-PTE_U=0 redesign: with the kernel
     * heap unreadable from U-mode, every roottask field deref off a kernel-
     * allocated process_t would fault. Keep this comment around as a landmark
     * for the remaining process_t split.
     *
     * "debug_name" (executable path) also lived here. Moved to
     * root_process_t.debug_name — /proc readers consume it via /proc/<pid>/name
     * and DEVCTL_PROC_MAPDEBUG_BASE. Kernel diagnostic readers (shutdown.c /
     * event.c / stall-detector.c) gracefully degrade to "?" without it.
     */
    uintptr_t initial_sp;
    uintptr_t initial_ip; /* set by loader before SPAWN_DONE */
    uintptr_t base_addr;
    struct loader_context *lcp;
    struct procfs_ocb *ocb_list;
    struct kdebug_entry kdebug;
    thread_t *valid_thp;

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

    /* conf_table and rsrc_list previously lived here but were never read by the
     * kernel — roottask-side bookkeeping (sysconf and hwres respectively).
     * Moved into root_process_t; see servers/roottask/include/root-process.h.
     * pgrp/session/siginfo went the same way for the same reason — POSIX policy
     * isn't the kernel's job.
     */
    uint64_t start_time;
    uint64_t kids_running_time;
    uint64_t kids_system_time;
    uint64_t max_cpu_time; /* in nano-seconds */
    /* User time (running_time less system_time) when RLIMIT_CPU fired, plus one
     * so that 0 means it has not; what is billed after is the kill.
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
    bool querying;

    /* Set under process_vector_slock by the one kext_process_destroy that owns
     * the teardown; a concurrent destroy of the same pid sees it and backs off.
     */
    bool destroying;

    /* Set under process_vector_slock by kext_reparent while it moves this
     * process between child lists; kext_process_destroy answers EAGAIN until it
     * clears, as it does for querying.
     */
    bool reparenting;
    unsigned pending_interrupts;

    /* Per-process vector spinlock (LOCK_CLASS_PROCVEC). Initialized by
     * kext_process_create. Serializes mutating operations on the per-process
     * vector_t structures ("fdcons", "chancons") against concurrent
     * searches/lookups — closing the TOCTOU between a ksys_connect_attach
     * reuse-search and a ksys_connect_detach vector_rem. Used in serial fashion
     * (acquire, vec op, release) — never nested under cop->lock or chp->lock.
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

    /* Per-channel spinlock (LOCK_CLASS_CHANNEL). Initialized at channel-create
     * time (channel.c). Protects the per-channel scalar state
     * (flags/process/chid/destroying) AND the send/receive/reply queues — see
     * doc/tex/KerFuncRef/ch03-channels-connections.tex.
     *
     * Lifetime: a chp->lock acquirer must keep chp alive — the message paths
     * hold a connobj_rcu read section (lookup_rcvid / sendv / sendnotification
     * / receivev open it), and _channel_destroy does rcu_sched_synchronize()
     * before freeing chp. chp->lock < cop->lock by class rank; always drop
     * chp->lock before force_ready / ready / block (SCHED ranks below CHANNEL).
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

/* Pin chp for a match, with chp->lock held.
 *
 * Returns false once a destroy has begun, which leaves nothing to match.
 */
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

struct channel_async_entry {
    struct channel_entry ch; /* basic channel_entry */
    struct sigevent event;   /* the event to be sent for notification */
    process_t *ev_prp;       /* the process who registers the event */
};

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
    unsigned num_curr_msg;         /* how many msgs in the channel send queue */
    struct _cred_info cred;        /* credential */
    void *free;                    /* free buffer list */
    struct global_msg_entry *tail; /* points to the tail of the queue */
    connect_t *cons; /* connection list for cleanup when channel is destroyed */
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
    uint8_t zero;
    uint16_t flags; /* COF_* */
    /* Non-zero while this connection holds one notification_souls reservation
     * for its disconnect notice (object_reserve at attach on a channel with
     * RTMUX_FLG_CHF_DISCONNECT; released by connect_detach once the notice is
     * delivered, or by connect_soul_free). Placed after "flags" so it uses the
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
            uint64_t key; /* msg_key_data word for its rcvids */
        } remote;
    } un;

    /* The link that names this connection while it is on a master's VCONNECT
     * chain or on a global channel's cons list (LINK2), so it comes off without
     * a walk under the lock. Set only on those two lists.
     */
    connect_t **prev;

    /* Per-connection spinlock (LOCK_CLASS_CONNECT). Initialized at
     * ksys_connect_attach time. Covers "flags" (CLOEXEC/NONBLOCK mutations from
     * ksys_connect_flags) and the "next"/"prev" chain when adding/removing
     * VCONNECT siblings. It does NOT cover the "links" refcount, which is
     * atomic (see the field comment above); do not reintroduce a cop->lock
     * around links. The kernel-pointer fields process/channel are read under
     * the lock when they could race with destroy.
     *
     * Lock order: chp->lock (LOCK_CLASS_CHANNEL) before cop->lock
     * (LOCK_CLASS_CONNECT).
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

/* Entries for the sporadic scheduling policy */

/* Single replenishment object per schedinfo, used in a list */
typedef struct _ss_replenish {
    struct _ss_replenish *next; /* Next item to replenish */
    thread_t *thp;              /* Thread to replenish */
    uint64_t amount;            /* Amount to replenish by (nsec) */
    uint64_t repl_time;         /* When to replenish this item (nsec) */
} sched_replenish_t;

/* Incorporated into the schedinfo below //This information is shared between
 * threads with the same policy struct _ss_attr { struct _ss_attr *next; uint8_t
 * low_priority; //Low priority to drop to when empty uint8_t refcount; //Number
 * of people sharing this attribute uint16_t max_repl; //Maximum numer of
 * replenishments uint64_t repl_period; //Period of the replenisment (nsec)
 * uint64_t init_budget; //Initial budget for the thread (nsec) };
 */

/* This information must be maintained per thread */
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

/* End entries for the sporadic scheduling algorithm */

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
            void *reserved;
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

    /* Resume points of xfer_iov_sum(), which totals and checks an iov array of
     * the caller a step at a time: the array, its part count, how many entries
     * are done and the bytes they add up to. A send checks two arrays before it
     * can rendezvous, hence two. Together with xcur below they live from a
     * KCALL_RESTART to the entry it leads to and no longer: xfer_resume is that
     * call's number plus one, or 0, xfer_resume_sp the caller's stack pointer
     * (a signal handler that runs before the restart and makes the same call is
     * on a deeper frame), and xfer_begin_call() drops them at any other kernel
     * entry.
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

    /* The following is used to hold arguments when a thread blocks to make them
     * easy to access in another threads context. Only a very small number of
     * arguments need to be saved.
     */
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

#define RTMUX_NOIOV \
    (1UL << (8 * sizeof(uint32_t) - 1)) /* Must agree with sparts/rparts */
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
            uint32_t saved_timeout_flags;
            long incr; /* saved sync_t.count (same type) */
        } mu;
        struct { /* Used by async_flags processing in an SMP machine */
            uint32_t save_ip;
            uint32_t save_type;
            uint32_t code;
            uint32_t fault_type;
            uint32_t fault_addr;
        } async;
        struct { /* Used to hold stuff during thread creation */
            void *arg;
            const struct _thread_attr *attr;
            void (*exitfunc)(void *status);
            const struct _thread_attr *real_attr;

            /* The creator lent its priority for the wait in thread_create;
             * thread_specret ends the loan once it has woken the creator.
             */
            int creation_loan;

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

    /* Dispatch ready-queue linkage. Distinct from PRIL_ENTRY_FIELDS
     * (next.thread/prev.thread at the head of this struct) so the
     * sync_slock-protected PRIL wait lists and the sched_slock-protected
     * dispatch ready queues never write to overlapping bytes — closing a
     * cross-protocol corruption race. FreeBSD's struct thread separates td_runq
     * from td_slpq for the same reason. Manipulated only via LINK3_BEG /
     * LINK3_END / LINK3_REM under sched_slock; back-converted to thread_t* via
     * link3_to_thread().
     */
    LINK3_NODE link3_link;
    struct cpu_thread_entry cpu; /* Must be just before 'reg' field. */
    CPU_REGISTERS reg;

    /* Trap auxiliary fields — populated by kernel_exit before sret to U-mode.
     * Trap entry reads these at fixed offsets from sscratch (which holds
     * &thp->reg) to bootstrap the kernel stack and tp. Must be immediately
     * after reg (accessed as reg + FRAME_SIZE + N).
     */
    struct {
        uint64_t kernel_sp; /* per-CPU kernel stack top */
        uint64_t kernel_tp; /* per-CPU cpupage pointer (tp in S-mode) */
    } trap_aux;

    /* Destroy-claim — single-writer barrier for thread_destroy().
     *
     * Set 0 at thread_create (post-object_alloc reset). thread_destroy()
     * atomically CASes 0→THREAD_DESTROY_CLAIM_ACTIVE; dead join/detach may
     * reserve 0→THREAD_DESTROY_CLAIM_RESERVED_BASE + cpu while holding
     * vec_slock, then consume that reservation in thread_destroy() on the same
     * CPU. A caller that fails the CAS bails (another path owns destruction).
     * Deferred-return paths (running on another CPU, force_ready failed, FPU on
     * another CPU, alloc'd stack proc-time teardown, zombie return) release the
     * claim with an atomic store-0 before returning, so the next caller can
     * pick up. The committed path past the zombie check holds the claim through
     * object_free(); the soul's next allocator resets the field via
     * thread_create.
     *
     * Closes the lifecycle.c:701 double-remove crash by ensuring at most one
     * caller reaches vector_rem(&prp->threads, tid).
     */
    volatile unsigned destroy_claim;

    /* Lifetime pins for pointers promoted from tthread_rcu read sections.
     *
     * A caller may pin only while the thread is still protected by RCU or by
     * another subsystem lock that proves the object cannot be recycled. The
     * destroy path removes the thread from prp->threads, drains tthread_rcu,
     * then waits for this counter to reach zero before object_free().
     */
    volatile unsigned pin_count;

    /* Link on as_prp->as_borrowers while as_prp is another process's address
     * space; as_borrow_pprev is NULL while unlinked. Guarded by
     * thread_as_slock.
     */
    thread_t *as_borrow_next;
    thread_t **as_borrow_pprev;

    /* Saved syscall argument registers (a0..a5), captured at every kcall entry.
     * KCALL_RESTART restores these into the saved register frame before the
     * user PC is rewound to the ecall, so a re-executed syscall sees its
     * ORIGINAL arguments.
     *
     * Without this, a blocking syscall whose a0 was overwritten with a
     * return/status value (SETKSTATUS == write reg.gpr[A0]) and then
     * KCALL_RESTART'd would re-issue the ecall with a0 = status, not the
     * original arg — e.g. a replied msg_send(coid=3) restarted as
     * msg_send(coid=0) and went to the wrong server. RTMux restores the saved
     * argument registers on restart so a re-executed syscall always sees its
     * original arguments.
     */
    uint64_t kcall_c_args[6];

    /* PRIO_PROTECT (priority ceiling) bookkeeping. held_ceilings[] is the
     * unordered multiset of ceilings for the PRIO_PROTECT mutexes this thread
     * currently holds; held_ceiling_floor caches their maximum (the effective
     * ceiling boost). Releasing a mutex removes its ceiling and recomputes the
     * max, so an out-of-order release drops the boost to the next-highest held
     * ceiling instead of staying pinned at the historical max.
     *
     * The store is bounded: past HELD_CEILING_MAX simultaneously-held ceilings
     * the exact set no longer fits, so held_ceiling_saturated latches and the
     * floor is kept conservatively high (never lowered until the thread fully
     * unwinds to zero holds). That path only over-elevates priority briefly and
     * never under-protects (no inversion); realistic nesting stays well under
     * the cap and is tracked exactly.
     *
     * Placed at the tail of thread_t on purpose: earlier fields (the args
     * union, kcall_c_args, the SIZEOF_VTHREAD boundary) sit at offsets other
     * code depends on, so this bookkeeping is appended rather than inserted.
     */
    uint8_t held_ceilings[HELD_CEILING_MAX];
    unsigned held_ceiling_n; /* wide enough that no realizable nesting wraps */
    uint8_t held_ceiling_floor;
    bool held_ceiling_saturated;

    /* A ConnectDetach of this thread between a KCALL_RESTART and the call made
     * again: the connection, the id it was given, the coid whose slot it has
     * hidden (vector_hide) and alone may free, and the thread and virtual
     * thread its wakes go on from. detach_cop is NULL when there is none. A
     * thread killed or cancelled first finishes the detach
     * (connect_detach_complete).
     */
    connect_t *detach_cop;
    uint64_t detach_handle;
    uint32_t detach_coid;
    uint16_t detach_tid;
    uint16_t detach_vtid;

    /* Priority loans (docs/pi-pc-design.md "Base and Effective Priority").
     * real_priority is the thread's own base; these carry what other threads
     * lend it, and the effective priority (thp->priority) is the maximum of all
     * four. They are plain words so the IPC fast path lends without allocating
     * or taking a lock.
     *
     * msg_loan: the request (a client in REPLY on this thread) or notification
     * being served, or a waiting creator's priority until a new thread first
     * runs; priority, request flag and generation packed as described in
     * <thread-prio.h>.
     *
     * pend_loan: the highest send or notification still queued on the channel
     * this thread serves; raised when one is queued, reset from the queue head
     * when this thread receives or replies. Packed with that channel, the one
     * this thread last received on (thread_last_chid), in one word.
     *
     * pi_loan: the highest priority a PI waiter or a PRIO_PROTECT ceiling
     * lends: the cached result of the owned-turnstile walk, refreshed under
     * sync_pi_slock (sync_pi_target_locked).
     *
     * Only the accessors in <thread-prio.h> and kernel/sync/wait.c write these
     * and real_priority; scripts/check-prio-writes.sh enforces that.
     */
    uint64_t msg_loan;
    uint64_t pend_loan;
    uint8_t pi_loan;

    /* Link in a hart's list of servers whose priority settle a client's
     * departure deferred (thread_prio_defer_settle), and that hart plus one, or
     * 0 when not queued. Both are written under prio_defer_slock. Appended at
     * the tail like the fields above.
     */
    thread_t *prio_defer_next;
    uint8_t prio_defer_cpu;

    /* A reap whose grace period outlasted thread_destroy's wait, queued for
     * thread_reap_poll: the link and grace period (goal, pending harts, and
     * deferred callbacks). Written by the reaper before the push and by the
     * poll after the take.
     */
    thread_t *reap_next;
    struct rcu_head *reap_deferred;
    uint64_t reap_harts;
    uint32_t reap_goal;

    /* timestamp_last_block value the stall detector has already reported for
     * this thread (stall_scan_roottask_waiters, CONFIG_STALL_DETECTOR). Written
     * only by that scan, which runs on the boot hart alone; 0 = never reported.
     * Appended at the tail like the fields above.
     */
    uint64_t stall_reported_ts;

    /* Resume cursor of a bounded msg_readv / msg_writev transfer (xfermsg).
     * Each side is an entry index into its vector and a byte offset to move
     * forward from that entry (an offset still to be skipped is kept whole), so
     * a restart neither rescans the entries it passed nor trusts them. Valid
     * while armed, for the thread pair, vectors, offsets and message length of
     * the transfer that saved it, and dropped with the iov scan state. Appended
     * at the tail like the fields above it.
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

    /* Wakeups of this thread so far: every path that ends a wait counts one
     * (thread_note_wakeup). A waker that reads it while the thread waits names
     * that wait (force_ready_wait): the same value later means the thread has
     * not been woken since. Appended at the tail.
     */
    uint32_t wake_seq;

    /* The lockless wait the thread has open: its wake_seq and its kind
     * (thread_wake_token), or 0 when none is open. NANOSLEEP and INTR have no
     * lock that decides who wakes the thread, and force_ready, the sleep timer,
     * the PLIC path and the msg copier's publisher may each try at once on
     * different harts; ready()'s duplicate test runs under a per-hart lock, so
     * two of them used to queue the thread twice, and its stale entry later
     * dispatched it after it died. A waker takes the token (thread_wake_claim),
     * naming the wait and its kind, so one that saw a sleep cannot end an
     * interrupt wait that reads the same count, or the reverse.
     * thread_note_wakeup closes it past the wait it ends, however that wait
     * ended, and the thread opens the next one as it enters it
     * (thread_wake_open), so a late waker that saw an earlier wait loses.
     */
    uint64_t wake_token;

    /* The priority list this thread is queued on while READY (DISPATCH_LINK_*),
     * under that run queue's lock; its priority may differ meanwhile.
     */
    uint8_t qprio;

    /* A long send the msg copier delivers to a parked receiver (msg_copy_* in
     * kernel/ipc/fastmsg.c), with this thread as one endpoint: the receiver,
     * whose record holds the job, or the sender (MSG_COPY_SENDER, peer naming
     * the receiver). Under msg_copy_slock. Both endpoints are claimed
     * (MSG_DELIVERY) for the whole job, which is what keeps them allocated, so
     * the record needs no allocation of its own. state is cleared when a thread
     * is set up (thread_recycle_reset) and when the job ends. Appended at the
     * tail like the fields above.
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
    /* Dispatch-owner tripwire (kernel/debug/dispatch-owner.c): 1 + the hart
     * whose pc_curthread this is, or 0, claimed and released with a
     * compare-and-swap by that hart; and the thread's last dispatch and last
     * wakeup, for the report. Real threads only: a vthread soul ends before
     * these fields.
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

static inline void thread_note_wakeup(thread_t *thp)
{
    /* However the wait ended, it is closed now, before the count moves, and the
     * next one stays closed until the thread opens it as it enters that wait
     * (thread_wake_open). The count moves before the state leaves the old wait:
     * a waker that reads the new count and the old state finds no token to
     * take, and cannot ready the thread a second time while this wake is still
     * queueing it. The count's release orders the close before it.
     */
    __atomic_store_n(&thp->wake_token, 0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&thp->wake_seq, 1, __ATOMIC_ACQ_REL);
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

/* thread_wake_claim() for a waker that goes by thp's state, from another thread
 * or from a trap: claim only if thp reads as state once wait seq is seen open.
 * A state read before that may be left from the wait before, of this kind too:
 * the thread has since run, and opened wait seq, but not yet published its
 * state, and a claim taken then would be spent on a thread no one readies,
 * which would sleep with nobody able to end its wait. Having seen the token,
 * the state read after it is the thread's running state or one it published
 * later. The first fence is for a caller that already saw the state published:
 * the token read after it is then that wait's open one or a later value, not
 * one from before the open.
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

/* Map a dispatch-list LINK3_NODE pointer back to its enclosing thread_t. The
 * dispatch ready queue (kdispatch_t.ready[pri].head/tail) stores LINK3_NODE*
 * values that point at &thp->link3_link; this helper does the container_of()
 * back-conversion.
 *
 * Returns NULL for a NULL node.
 */
static inline thread_t *link3_to_thread(LINK3_NODE *node)
{
    return node ? (thread_t *) ((char *) node -
                                __builtin_offsetof(thread_t, link3_link))
                : (thread_t *) 0;
}

#endif /* KERNEL_INTERNAL — close thread_t gate */

enum {
    SYNCEVENT_SUBTYPE_EVENT,
    SYNCEVENT_SUBTYPE_PRIORITYCEILING,
    SYNCEVENT_SUBTYPE_CLOCKID
};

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
    ktimer_t *pending;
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

    /* Per-object spinlock (LOCK_CLASS_TIMER). Initialized by timer_alloc() in
     * time/timer-core.c; covers the per-tip state fields
     * (flags/itime/event/thread/clockid; overruns is updated atomically, as
     * timer_rearm adds to it under the wheel lock alone). The expiry
     * (timer_rearm) and timer_retire also write flags and itime under the wheel
     * lock alone, so a holder of this lock reads those under the wheel lock
     * too. Acquired before timer_wheel_slock when both are needed (see
     * doc/tex/KerFuncRef/ch06-timers-clocks.tex).
     */
    kspinlock_t lock;
} ktimer_t;

/* WARNING: it is very important that this structure be kept a power of 2
 *          for performance reasons. You have to change the definition
 *          of LOG2_SIZEOF_INTRLEVEL if this structure changes.
 */
struct interrupt_level {
    struct interrupt_entry *queue;
    struct intrinfo_entry *info;
    signed short cascade_level;
    unsigned short config;
    unsigned short level_base;
    unsigned short mask_count;
    uint64_t reserved;
#define LOG2_SIZEOF_INTRLEVEL 5
};

/* interrupt_t.kind discriminator for the direct IST wake model. Records which
 * of the three attach paths produced this entry, so the trap handler can
 * dispatch delivery correctly:
 *
 *   INTR_KIND_THREAD  — interrupt_attach_thread().  Trap delivers a
 *                       wake to "thread" inline:
 *                       ready() if STATE_INTR, atomic_or otherwise.
 *
 *   INTR_KIND_EVENT   — __interrupt_attach_event().  Trap calls
 *                       sigevent_deliver_inline(&event, NULL) which
 *                       dispatches on event.sigev_notify
 *                       (SIGEV_NOTIFICATION/SIGEV_UNBLOCK/...).
 *
 *   INTR_KIND_HANDLER — internal-only attach with a function-
 *                       pointer callback that runs in trap context.
 *                       Used by the timer-side STIMER path
 *                       (clock_handler) and the trace subsystem
 *                       (core.c em_event / em_st).  The public
 *                       interrupt_attach() form is removed; only
 *                       kernel-internal callers reach this case.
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

    /* The registered sigevent for INTR_KIND_EVENT, and the kind discriminator
     * above. For INTR_KIND_THREAD / INTR_KIND_HANDLER, "event" is unused
     * (zeroed at attach time).
     */
    struct sigevent event;
    uint8_t kind;

    /* Non-zero when this INTR_KIND_EVENT source holds one notification_souls
     * reservation for allocation-free SIGEV_NOTIFICATION delivery from the trap
     * handler (object_reserve at attach, object_unreserve at detach).
     */
    uint8_t nresv;

    /* Hart this IRQ source is pinned to. 0xFF = no owner (broadcast). Set by
     * interrupt_attach_kcall under intr_attach_slock, after
     * interrupt_attach_commit and before the unmask, so no detach or reattach
     * of a sibling falls between the commit and the pinning. The PLIC unmask
     * callback consults plic_owner_hart[] (which mirrors this for fast lookup
     * without walking interrupt_vector).
     */
    uint8_t owner_hart;
};

/* The object an interrupt_t soul really is: the entry, then its link on the
 * owner's process_t.interrupts list. The link lives outside struct
 * interrupt_entry so the query copy-out (sizeof(struct interrupt_entry)) keeps
 * its layout. An interrupt_t * converts to its soul with INTR_SOUL().
 * proc_pprev is NULL once the entry has been claimed off the list for release.
 */
typedef struct interrupt_soul {
    interrupt_t entry;
    interrupt_t *proc_next;
    interrupt_t **proc_pprev;
} interrupt_soul_t;

#define INTR_SOUL(itp) ((interrupt_soul_t *) (void *) (itp))

#endif /* KERNEL_INTERNAL — close sync_event_t / ksync_t / ktimer_t / \
          interrupt_entry gate */

/* struct interrupt_query_entry — copy-out target for query_object
 * (_QUERY_INTERRUPT). Public so roottask /proc readers can inspect fields. The
 * kernel and roottask share this one layout: "info" holds the scalar fields of
 * the attachment, copied one by one (handler is a function pointer that's only
 * useful on the kernel side, but roottask shovels it through to userspace /proc
 * readers). The kernel-private struct interrupt_entry is larger, so embedding
 * it on the kernel side would put pid, tid, vector and event past where
 * roottask reads them.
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
    int id;          /* Dispatch grou id */
    unsigned sindex; /* sort index */
    unsigned __pad;  /* Align ready array on 8 bytes */
    void *bumper;    /* Must be zero to stop smp_resched() */
    /* Per-CPU sched lock. Each pcpu_array[hart].pc_dispatch carries its own
     * kspinlock_t — same-CPU dispatch mutations (ready, unready, mark_running,
     * select) hold only the local instance's lock. Cross-CPU operations
     * (ready_default routing thp to another hart, force_ready on a remote thp,
     * select_thread's steal scan) take the target's lock, acquiring in
     * ascending hart-id order if more than one is needed.
     *
     * Rank class is LOCK_CLASS_SCHED. lock_debug treats multiple
     * LOCK_CLASS_SCHED locks as an "instance-aware" rank, ordered by lock
     * address — equivalent to ordering by hart_id since
     * pcpu_array[hart].pc_dispatch addresses are stable.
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

    /* Free souls held back for allocation-free realtime delivery. Non-realtime
     * object_alloc keeps (total - used) > reserved, growing rather than dipping
     * below the floor; object_alloc_reserved bypasses the floor. Grown by
     * object_reserve at attach/create of a SIGEV_NOTIFICATION IRQ/timer source,
     * released by object_unreserve at detach/destroy. Mutated under soul_slock.
     */
    uint32_t reserved;
    uint16_t counter;
    uint8_t align; /* Alignement requirement on soul */
    uint8_t flags; /* Soul flags */
} soul_t;

/* There is no tIntrEvent type and no intrevent_pending queue. All sigevent
 * producers deliver inline via sigevent_deliver_inline() (kernel/ipc/event.c).
 */


typedef struct hash_entry {
    uint32_t mask;
    void **table;
} hash_t;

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

/* struct fault_info — passed by pointer to vm_ops fault callbacks (kernel
 * mm_fault as well as roottask as_fault). The body is not gated because
 * roottask's as_fault touches info->vaddr / info->sigcode; info->prp is
 * declared as "void *" here (it's a kernel-allocated process_t that roottask
 * cannot deref anyway). The kernel side has its own typedef-via-process_t
 * earlier — this is the shared-layout mirror, which the kernel sees as struct
 * fault_info_shared and checks against its own below; make check-kcall-layouts
 * compares the two in the built kernel and roottask.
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
