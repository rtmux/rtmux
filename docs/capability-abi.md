# RTMux Capability ABI Contract

This document is the append-only contract for kernel authority visible to libc,
roottask, servers, and tests. It is not a compatibility layer: POSIX behavior is
implemented above this ABI in libc and user-mode services.

## Core Rules

Append-only rule: keep existing kernel-call numbers, object tags, rights bits,
and errno meanings stable. New authority-bearing calls must add a row to the
kernel-call authority ledger before they land.

New kernel calls that accept flags, options, or rights must define the accepted
bits and reject any other bit with `EINVAL` before allocating or publishing an
object. This keeps a future bit assignment from changing the meaning of a call
made by an older binary.
`channel_create` rejects undefined flag bits with `EINVAL`; callers that passed
such bits previously may have seen them stored or silently discarded.
`interrupt_wait` likewise rejects undefined flag bits instead of ignoring them.
Interrupt attachment calls reject flag bits outside `RTMUX_INTR_FLAGS_ALL`.
An attachment with `EXCLUSIVE` fails with `EBUSY` when its level already has
an attachment, and any attachment to a level holding an exclusive one fails
with `EBUSY`; both checks and the insertion happen under one lock, and a failed
attach leaves no interrupt object behind.
Timer settime accepts zero (relative) or `TIMER_ABSTIME`, timer info accepts SEARCH and
RESET_OVERRUNS, and timeout input accepts `TIMER_ABSTIME` and the eleven
`RTMUX_TIMEOUT_*` state bits. Other bits, including internal timer state, are
rejected.
Timer creation also rejects undefined `sigev_notify` bits and unsupported
event types before allocating a timer; `SIGEV_FLAG_CRITICAL` remains accepted.
`msg_readiov` accepts only its REPLY and CURSOR option bits and rejects all
others before claiming a message.
`connect_flags` accepts only CLOEXEC and REVOKE_SEND in its mask and value;
REVOKE_SEND still uses the mask as the one-way operation selector.
Notification sends accept an 8-bit priority, the REPLACE and IF_UNIQUE bits, or
the `-1` priority sentinel; other bits are rejected. A process without
`RTMUX_PRIV_CAP_SCHED` notifies at no more than its own priority: a higher
priority is lowered to the calling thread's current priority, silently, in
`msg_send_notification` and in the explicit `sigev_priority` of a
`SIGEV_NOTIFICATION` event given to `timer_create`, `timer_timeout`,
`interrupt_attach_event` or `msg_deliver_event`. A registered event keeps the
priority it was held to when it was registered, and `timer_info` reports that
value. `msg_deliver_event` delivers an event for the client that armed it: when
that client lacks the capability, the event is also held to the priority the
client's thread has set (its real priority, without what it inherits) when the
event is delivered, whatever the server may use. The kernel keeps no record of
the priority the client had when it handed the event to the server. An event's
`-1` asks for the receiving process's priority, which that process sets with
`__sched_set` and a thread id of -1: it must be from 1 to 255, and at or above
`priv_prio` it requires `RTMUX_PRIV_CAP_SCHED`. When the thread the event is
for (the one that armed it, or for `msg_deliver_event` the client) lacks the
capability, a `-1` is also held to that thread's real priority at delivery. A
`-1` that `msg_deliver_event` delivers is held to the priority of the calling
thread as well, when its process lacks the capability, like an explicit one. The
kernel's own events are not held to these rules. A send with IF_UNIQUE is
dropped, and still returns success, when no receiver is waiting and the channel
holds an unreceived notification of the same priority, code and value with the
same source scoid, the connection identity a receiver sees in the notification;
connections that share one scoid share one identity. Otherwise the send
proceeds as usual: a waiting receiver gets it, since a notification it has
received no longer counts. The queued notification may come from any source
with that scoid, a sigevent included. Notifications at different priorities are
distinct, and so are a disconnect notice queued ahead of its priority and a
terminal-signal notification. With REPLACE set as well, REPLACE wins: if a
notification of that priority and code with the same scoid is queued, the first
such takes the new value and the send adds no entry. The options apply to
direct sends on a local channel only; a send over the remote IPC service
forwards the priority alone. Timer and other sigevent notification delivery
takes only the low 8 bits of an explicit `sigev_priority` and ignores the rest;
`-1` selects the receiving process's priority, held as above.
A notification send at priority 0 fails with `EINVAL` whether it would be
queued or handed to a waiting receiver. A send over a connection to a global
channel fails with `ENOSYS`, as a message send there does: a global channel has
no owning process and takes no receive. A timer, timeout or interrupt
event aimed at one could never be delivered, so `timer_create`,
`timer_timeout` and `interrupt_attach_event` refuse it with `EINVAL`, and
refuse a notification over a connection that does not exist or lacks the
send right with `EBADF`. Notifications that `msg_send_notification` sends over another
process's connection may keep at most 256 entries queued on one channel at a
time; a send that would queue another fails with `EAGAIN`, while one that is
dropped by IF_UNIQUE, replaces a queued value, or folds into the identical
notification at the tail of its priority still succeeds. A place comes back
when a receive takes the last count of a queued notification. The cap is one
per channel, shared by every other process: a client that fills it makes the
sends of all other clients on that channel fail with `EAGAIN` until the owner
receives. A per-sender cap would not bound the walk, which is what the cap is
for. The owner's own sends, sigevent notifications (`msg_deliver_event`
included) and kernel notifications are not counted: refusing a sigevent would
drop an event the server or a timer owes its client (see `docs/rt-budgets.md`,
"Notification REPLACE and IF_UNIQUE walk").
A send over another process's connection must carry a code from
`_NOTIFICATION_CODE_MINAVAIL` (0) to `_NOTIFICATION_CODE_MAXAVAIL` (127) and
fails with `EINVAL` otherwise, whether it would be queued, handed to a waiting
receiver or forwarded over remote IPC. A notification keeps its code in 8
signed bits, and the negative codes are the kernel's (unblock, disconnect,
death and signal notices) or the receiving process's own (roottask's process
events), so a larger code would wrap into them. A process may still send a
negative code to its own channel, as libc's dispatch unblock does. A
`SIGEV_NOTIFICATION` sigevent whose connection names another process's channel
is held to the same range: `timer_create`, `timer_timeout` and
`interrupt_attach_event` refuse it with `EINVAL` when it is registered,
`msg_verify_event` and `msg_deliver_event` refuse it too (the connection is
looked up in the process of the thread the event is for, the client's for a
server's delivery), and a timer or interrupt event whose connection has come
to name another process's channel since is not delivered. The kernel's own
events to roottask keep their negative codes.
Thread creation accepts the defined detach, scheduling, scope and initial
cancellation attribute bits, and rejects other attribute flag bits before
creating a thread. Process contention scope remains unsupported.
The private debug-attach call accepts 0, `_DEBUG_FLAG_RLC`, `_DEBUG_FLAG_KLC`
or both. Its errors come in this order: `EPERM` without `RTMUX_PRIV_CAP_DEBUG`
(from the private-call dispatch), `EINVAL` for any other flag bit, then
`ESRCH` for a missing pid, `EINVAL` for roottask's pid, `ENOMEM` when no
debugger object is left, and `EBUSY` for a process that already has a
debugger or whose debugger is still being detached. Callers that passed an
undefined bit previously had it stored, or saw `ESRCH` or `EBUSY` for it.
`connect_attach` with `RTMUX_SIDE_CHANNEL` in its index takes the first free
side-channel id, so the index must be exactly `RTMUX_SIDE_CHANNEL`; any other
bit beside it fails with `EINVAL` before a connection is made, where it used
to be dropped. Connection flags go in the flags argument.
`connect_attach` accepts only CLOEXEC, NOSHARE and NETCON in its flags
(`RTMUX_CONNECT_ATTACH_FLAGS_ALL`). DEAD, NONBLOCK, ASYNC and GLOBAL used to be
accepted with no effect of their own (like any nonzero flags, they only cost a
SYSTEM-capable caller its exemption from `RLIMIT_NOFILE`); they now fail with
`EINVAL` before a connection is made, like any other bit. DEAD remains a flag
the connection-info query reports, and GLOBAL one the kernel keeps on a
global-channel connection.

Capability is authority; namespace is presentation. A path, pid, uid, gid,
global chid, or guessed integer can select a presentation object, but it cannot
grant authority by itself. No kernel syscall grants authority through a name,
pid, uid, global id, or guessed integer.

The current object classes are `RTMUX_CAP_TYPE_ENDPOINT`,
`RTMUX_CAP_TYPE_PROCESS`, and `RTMUX_CAP_TYPE_THREAD`. Endpoint capabilities
carry `RTMUX_CAP_ENDPOINT_SEND`, `RTMUX_CAP_ENDPOINT_RECEIVE`, and
`RTMUX_CAP_ENDPOINT_GRANT`. Process capabilities carry
`RTMUX_CAP_PROCESS_INSPECT`, `RTMUX_CAP_PROCESS_MAKE_THREAD`,
`RTMUX_CAP_PROCESS_CONTROL`, and `RTMUX_CAP_PROCESS_KILL`. Memory-map rights use
`RTMUX_CAP_MEM_MAP_READ`, `RTMUX_CAP_MEM_MAP_WRITE`, and
`RTMUX_CAP_MEM_MAP_EXEC`; W|X mappings are rejected at the VM boundary.

Capability ids are `uint64_t`, with the generation in the high 32 bits and the
slot in the low 32 bits. A stale generation returns `ESTALE` in the cap table and
the public endpoint-cap send path reports stale or forged handles as `EBADF`.
Rights checks are type-local: typed lookups reject the wrong object class before
testing the rights mask.

Delegation is monotonic. `rtmux_cap_delegate()` and `rtmux_cap_transfer()` may
only reduce rights. Transfer metadata is bounded by `RTMUX_CAP_TRANSFER_MAX`;
oversize native transfer vectors fail `E2BIG` and invalid vectors allocate no
partial handles.

Revocation is group-scoped and object-safe. Revoking a root handle revokes the
handles delegated or transferred from it; independent roots to the same object
remain independent. Every cap-bearing recycled object must revoke before free,
and cross-process endpoint or global-channel capabilities must fan out revoke by
object pointer before the soul can be reused. The fan-out revokes one table at a
time, so a transfer of a capability naming that object fails `ESTALE` in the cap
table for as long as the walk runs, and no copy can pass into a table the walk
has already done.

POSIX fds remain small process-local `int` indexes. They may refer to
capability-backed connections, but the fd value is not itself a global
generation-tagged capability.

## Error Shape

| Condition | Error |
| --- | --- |
| Malformed, zero, wrong-generation, or wrong-slot cap-table handle | `ESTALE` |
| Public endpoint-cap operation on a stale or forged endpoint handle | `EBADF` |
| Requested rights not present | `ESTALE` in the cap table, `EBADF` through fd/cap send |
| Zero-right allocation, delegation, transfer, or lookup | `EINVAL` |
| Oversize transfer metadata | `E2BIG` |
| Missing private or typed-process authority | `EPERM` |
| Unsupported reserved syscall slot | `ENOSYS`; no authority |

## Memory Accounting

Capability tables use fixed slot arrays owned by the process or subsystem that
created them. Slot growth is checked against `uint32_t` slot ids; generation wrap
retires the slot instead of silently reusing a handle. `/cap/self` exposes
self-scoped allocation, delegation, transfer, revoke, denied-lookup, and retired
slot counters for regression evidence without exposing another process's table.

## Self-Only Exceptions

The kernel may expose self-only calls that do not name another object and do not
grant authority: current-thread scheduling/yield, current-thread timeout/wait,
caller-local TLS/cpupage setup, and current-process diagnostics. Cross-process
or cross-object variants must use a held capability or fail closed.

## Kernel-Call Authority Ledger

| Kernel call | Authority class | Rule |
| --- | --- | --- |
| `__KSYS_NOP` | self only | Caller-local observation or yield; no object lookup and no authority amplification. |
| `__KSYS_TRACE_EVENT` | diagnostic | Diagnostic surface; production grants come from bootstrap/private capability policy. |
| `__KSYS_PRIV` | private capability class | Sub-ID dispatch is gated by `kernel/include/private/priv-calls.h` and caller `priv_caps`. The `DEBUG_INJECT` sub-ID (class `RTMUX_PRIV_CAP_INJECT`, bit 14) exists only with `CONFIG_DEBUG_INJECT=y`: it can stall or hang another hart, hold the console lock on one (`spin-console`), and fail one allocation, so only `/bin/inject` holds it (a separate toolbox copy with its own boot-manifest grant). With the option off the sub-ID is unbound and a privileged caller gets `ENOSYS`; a caller without the cap gets `EPERM`. |
| `__KSYS_DBGPRINT` | diagnostic | Debug surface; production grants come from bootstrap/private capability policy. |
| `__KSYS_SPARE2` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_SPARE3` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_SPARE4` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_SYS_CPUPAGE_GET` | self only | Reads caller-visible syspage/cpupage values only. |
| `__KSYS_SYS_CPUPAGE_SET` | self only | Sets caller process-local storage only; no object lookup. |
| `__KSYS_SYS_SPARE1` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_MSG_CURRENT` | self only | Reports caller IPC state only. |
| `__KSYS_MSG_SENDV` | endpoint capability | Requires endpoint send authority through a coid or endpoint cap. |
| `__KSYS_MSG_SENDVNC` | endpoint capability | Non-cancelable variant of send; requires the same endpoint authority. |
| `__KSYS_MSG_ERROR` | live transaction | Operates on a live server rcvid/reply transaction. |
| `__KSYS_MSG_RECEIVEV` | held channel | Receives only on a caller-held channel. |
| `__KSYS_MSG_REPLYV` | live transaction | Replies only to a live rcvid owned by the server transaction. |
| `__KSYS_MSG_READV` | live transaction | Reads only from a live client/server transaction. |
| `__KSYS_MSG_WRITEV` | live transaction | Writes only to a live client/server transaction. |
| `__KSYS_MSG_READWRITEV` | closed slot | Removed slot; returns `ENOSYS` and grants no authority. |
| `__KSYS_MSG_INFO` | live transaction | Reports only live transaction metadata. |
| `__KSYS_MSG_SEND_NOTIFICATION` | endpoint capability | Requires endpoint send authority. |
| `__KSYS_MSG_DELIVER_EVENT` | live event target | Delivers only through validated event/notification state. |
| `__KSYS_MSG_KEYDATA` | live transaction | Operates only on live message key data. An operation other than VERIFY or CALCULATE is `EINVAL`, ahead of the cap check. CALCULATE needs `RTMUX_PRIV_CAP_IPC` (`EPERM` otherwise); VERIFY needs no cap, since it only checks a key against a client thread on one of the caller's own connections. |
| `__KSYS_MSG_READIOV` | live transaction | Reads iov metadata only for a live transaction. |
| `__KSYS_MSG_RECEIVENOTIFICATIONV` | held channel | Receives notifications only on a caller-held channel. |
| `__KSYS_MSG_VERIFY_EVENT` | live event target | Verifies caller-supplied event metadata; grants no new authority. |
| `__KSYS_CHANNEL_CREATE` | caller-owned channel | Creates only a caller-owned channel; gated globals mint a caller-held gate cap. |
| `__KSYS_CHANNEL_DESTROY` | caller-owned channel | Destroys only the caller-owned channel and revokes gate caps before free. A global channel is owned by the process that created it (`global_channel_t.creator`): a destroy from any other process needs `RTMUX_PRIV_CAP_IPC` (`EPERM` otherwise), and the creator's exit destroys the global channels it left. |
| `__KSYS_CHANNEL_SPARE0` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_CHANNEL_SPARE1` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_CONNECT_ATTACH` | endpoint or object gate | Attaches only to public endpoints or gated endpoints authorized by a held cap. |
| `__KSYS_CONNECT_DETACH` | held endpoint | Detaches caller-held coid or endpoint cap and revokes endpoint caps. |
| `__KSYS_CONNECT_SERVER_INFO` | held endpoint or process capability | Reports caller-held endpoint metadata; cross-process table walks require private process authority. |
| `__KSYS_CONNECT_CLIENT_INFO` | live transaction | Reports client info only for a live server transaction. |
| `__KSYS_CONNECT_FLAGS` | held endpoint | Changes flags/rights only on a caller-held endpoint. |
| `__KSYS_CONNECT_SPARE1` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_CONNECT_SPARE2` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_THREAD_CREATE` | self or process cap | Self create is local; cross-process create requires private class or `RTMUX_CAP_PROCESS_MAKE_THREAD`. |
| `__KSYS_THREAD_DESTROY` | process-local thread | Destroys only a thread in the caller process. |
| `__KSYS_THREAD_DESTROYALL` | self process | Marks only caller process threads for teardown. |
| `__KSYS_THREAD_DETACH` | process-local thread | Detaches only a thread in the caller process. |
| `__KSYS_THREAD_JOIN` | process-local thread | Joins only a thread in the caller process. |
| `__KSYS_THREAD_CANCEL` | process-local thread | Cancels only a thread in the caller process. |
| `__KSYS_THREAD_CTL` | process-local thread | Controls only caller-process threads. `RTMUX_TCTL_INTERRUPT` (data = 1-based tid) breaks a sibling's interruptible blocked call with `EINTR`; same-process only, `EAGAIN` unless the target waits in SEND, REPLY, RECEIVE, CONDVAR, SEM, NANOSLEEP or JOIN (never a mutex wait), `ESRCH` for an unknown tid. |
| `__KSYS_THREAD_SPARE1` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_THREAD_SPARE2` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_INTERRUPT_ATTACH_THREAD` | interrupt capability class | Requires IRQ private capability class. The holders are the device servers and the realtime fixtures in `docs/boot-manifest.md`; `/bin/teardown-span` holds it to attach threads to PLIC sources no device drives, so the interrupt-release phase of a thread exit is timed against a filled vector. |
| `__KSYS_INTERRUPT_ATTACH_EVENT` | interrupt capability class | Requires IRQ private capability class. |
| `__KSYS_INTERRUPT_DETACH` | held interrupt id | Detaches only caller-held interrupt state. |
| `__KSYS_INTERRUPT_WAIT` | held interrupt id | Waits only on caller-held interrupt state. |
| `__KSYS_INTERRUPT_MASK` | interrupt capability class | Requires IRQ private capability class. |
| `__KSYS_INTERRUPT_UNMASK` | interrupt capability class | Requires IRQ private capability class. |
| `__KSYS_INTERRUPT_SPARE1` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_INTERRUPT_SPARE2` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_INTERRUPT_SPARE3` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_INTERRUPT_SPARE4` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_CLOCK_TIME` | public read or time capability | Standard clock reads are public; runtime clock ids are process-local; setting time is private capability-gated. |
| `__KSYS_CLOCK_SPARE0` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_CLOCK_PERIOD` | time capability class | Clock period control is private capability-gated. |
| `__KSYS_CLOCK_ID` | process-local clock id | Maps only the caller process or one of its threads. |
| `__KSYS_CLOCK_SPARE2` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_TIMER_CREATE` | caller-owned timer or endpoint capability | Creates caller-owned timer ids; notification timers require endpoint send authority. |
| `__KSYS_TIMER_DESTROY` | caller-owned timer | Destroys only caller-owned timer ids. |
| `__KSYS_TIMER_SETTIME` | caller-owned timer | Arms only caller-owned timer ids. |
| `__KSYS_TIMER_INFO` | caller-owned timer | Reports only caller-owned timer ids. |
| `__KSYS_TIMER_SPARE0` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_TIMER_TIMEOUT` | self only | Blocks only the calling thread. |
| `__KSYS_TIMER_SPARE1` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_TIMER_SPARE2` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_SYNC_CREATE` | caller memory object | Initializes caller-provided sync state; no global lookup. |
| `__KSYS_SYNC_DESTROY` | caller memory object | Destroys caller-provided sync state; no global lookup. |
| `__KSYS_SYNC_MUTEX_LOCK` | caller memory object | Blocks on caller-provided sync state; no global lookup. |
| `__KSYS_SYNC_MUTEX_TRYLOCK` | caller memory object | Takes caller-provided sync state without waiting: held by another thread it fails `EBUSY` and queues nothing; no global lookup. |
| `__KSYS_SYNC_MUTEX_UNLOCK` | caller memory object | Unlocks caller-provided sync state; no global lookup. |
| `__KSYS_SYNC_CONDVAR_WAIT` | caller memory object | Waits on caller-provided sync state; no global lookup. |
| `__KSYS_SYNC_CONDVAR_SIGNAL` | caller memory object | Signals caller-provided sync state; no global lookup. |
| `__KSYS_SYNC_SEM_POST` | caller memory object | Posts caller-provided sync state; no global lookup. |
| `__KSYS_SYNC_SEM_WAIT` | caller memory object | Waits on caller-provided sync state; no global lookup. |
| `__KSYS_SYNC_CTL` | caller memory object | Controls caller-provided sync state; no global lookup. |
| `__KSYS_SYNC_MUTEX_REVIVE` | caller memory object | Revives caller-provided sync state; no global lookup. |
| `__KSYS_SCHED_GET` | process-local scheduler state | Reports only caller-process scheduler state. |
| `__KSYS_SCHED_SET` | process-local or scheduler capability | Caller-process changes are local; thread and process priorities at or above `priv_prio` require `RTMUX_PRIV_CAP_SCHED`. |
| `__KSYS_SCHED_YIELD` | self only | Yields the calling thread only. |
| `__KSYS_SCHED_INFO` | process-local metadata | Reports caller-process scheduler metadata without granting authority. |
| `__KSYS_SCHED_SPARE0` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_NET_SPARE0` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_NET_SPARE1` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_NET_SPARE2` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_NET_SPARE3` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_NET_SPARE4` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_NET_SPARE5` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_NET_SPARE6` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_NET_SPARE7` | closed slot | Reserved; returns `ENOSYS` and grants no authority. |
| `__KSYS_BAD` | closed slot | Bad-call sentinel; returns `ENOSYS` and grants no authority. |

## Handle Duplication Keys (`_IO_DUP` / `_IO_OPENFD`)

An I/O service (`_ioserv_access`) admits a dup or openfd of a handle only when
the sender names its own connection (same scoid), the sender is roottask (the
session plumbing and procfs), or the message carries a key that `msg_key_data`
VERIFY accepts for the sender's thread over the exact bytes preceding the key.
Equal uids, a root sender, or a guessed scoid grant nothing.

- **Key construction.** CALCULATE (needs `RTMUX_PRIV_CAP_IPC`) draws a fresh
  60-bit secret for the destination thread, stores it in the thread, and returns
  the low 32 bits of SipHash-2-4 of the message under that secret. The caller's
  seed argument is ignored. A thread with no secret never verifies. The wire key
  is 32 bits; the secret is not recoverable from samples (the earlier FNV-style
  hash was a bijection of its seed and was replaced; `capgate` keeps a model of
  it and shows a forgery from a minted pair is refused).
- **Entropy.** The kernel has no hardware RNG. Secrets come from a SipHash
  ratchet pool stirred by the cycle counter, the time base, the cpu number, the
  caller and a counter on every keydata call. That is timing jitter, not a
  CSPRNG: an attacker who can reproduce the exact cycle count of a mint could
  narrow the search. A hardware entropy source (virtio-rng or a boot seed)
  would remove this caveat. Nothing in the tree supplies one today: the boot
  path reads no FDT `/chosen/rng-seed`, no SBI call returns random bytes, and
  no Zkr `seed` CSR is used. When one exists, mix 64 bits of it into the pool
  once at boot (in `keydata_stir`'s state, `kernel/ipc/message-core.c`) and
  keep `KEYDATA_MAX_FAILS`: the bound limits online guessing whatever the seed
  quality. Closed as "kept, with the bound" until then.
- **VERIFY is an oracle.** It needs no cap and is only limited to client
  threads on the caller's own connections, so a caller can test guesses against
  the key of its own thread (send to its own channel, then VERIFY). Without a
  limit that is a 2^32 search (hours at most). Each minted secret is therefore
  retired after `KEYDATA_MAX_FAILS` (8) wrong VERIFYs, so a guess has about
  8 / 2^32 chance per mint, and every new mint costs a `/dev/tty` open or a spawn.
  The secret (60 bits) and its failure count (4 bits) are one word, so a wrong
  VERIFY is only ever charged to the secret it was compared against.
  A legitimate server sees EACCES on a stale key, never a retry window.
- **Spawn.** The loader thread asks `_PROC_SPAWN_FD` for a key per fd; the proc
  service serves only a child's own loader about its parent, only while fd
  inheritance is open, one fd per call, and only an fd the parent's spawn
  request offered (an explicit list entry other than `SPAWN_FDCLOSED`, or in scan
  mode a live non-close-on-exec fd at its own number). A scanned fd that is no
  longer live and inheritable when the key is asked for (another thread of the
  parent closed it, or closed it and opened another at its number) is answered
  EBADF rather than EACCES, and the loader skips it, as if the close had come
  before the spawn; so does an fd whose key reply names another connection than
  the one the loader attached, or whose dup the server no longer finds. A
  connection is named by the parent's endpoint cap for that fd alone: caps are
  generation-tagged and the kernel revokes an fd's cap when it is closed, so a
  close and reopen at the same number reads back another cap, even one that
  reaches the same server over the same shared connection. The loader compares
  the cap in the key reply with the one its lookup saw, and again after the
  dup; when the second differs, a close came while the dup was in flight and
  may have let the server copy the replacement, so the loader closes the
  child's copy and treats the fd as closed. An fd the spawn request listed still fails the spawn. An ordered child file action may also name a close-on-exec source for dup or fchdir. The loader keeps its original flag until the actions finish and closes remaining close-on-exec descriptors before starting the image. The thread key is
  scrambled at `_PROC_SPAWN_DONE`, `_PROC_SPAWN_EXEC`, and when the loader
  abandons loading. Untrusted code first runs after `process_startup(start)` in
  `_PROC_SPAWN_DONE` (spawn) or after the `process_exec` swap in
  `_PROC_SPAWN_EXEC` (exec); fd inheritance is closed before either.
- **`/dev/tty`.** The path service mints the opener's key; the open fails if the
  mint fails. A second mint for the same thread replaces the first key, but a
  thread cannot start a second open before the first link is followed (the open
  is one synchronous libc call), so the only way to lose a key is a signal
  handler that opens `/dev/tty` between the reply and the follow. That fails
  closed with `EACCES`; it grants nothing. Closed as by design.
- **Foreign-pid openfd.** An `_IO_OPENFD` naming another process's connection
  without a key returns `EACCES`; there is no uid or root fallback in the I/O
  service. libc reopens only its own `/proc/<self>/fd/N` by sending
  `_IO_OPENFD` itself. For another pid it sends the plain path open to roottask
  (`servers/roottask/path/procfs.c`, `procfs_fd_reopen`), which admits only a
  root-euid caller on the local node (`EACCES` otherwise, `EREMOTE` for a remote
  caller), checks the target fd is open (`EBADF`), and replies with a message
  link carrying the `_IO_OPENFD` plus a key minted for the opener's thread over
  those bytes. The service still enforces its own checks. Root foreign reopen
  therefore works again, but through a key the policy server issued, not an
  ambient service-side rule.
- **Remote node.** The remote-node fd path (a remote caller reopening, or the
  net-manager `msg_info` change) has no in-tree remote node to run against.
  The path service refuses non-local callers (`EREMOTE`) in both the `/dev/tty`
  and procfs mints, and `_ioserv_access` honors the roottask exemption only for
  a local sender, so nothing remote is admitted. Closed with that reason; a
  remote test needs a second RTMux node, which the QEMU gates do not provide.

### Committed spawn inheritance baseline

A focused positive baseline ran existing test bodies from pre-rebase revision `a7ed1ec`
(not part of the published history)
through temporary, uncommitted harness patches. In each of two four-hart
`CONFIG_DEBUG_INJECT=y` runs, all four listed/scanned `--dup-reopen`
key/dup-window cases passed (4/4, no skips), and the `--spawn-actions`
selection passed 55/55 with no skips. That selection includes the existing
CLOEXEC exclusion case, credentials, RESETIDS lookup and file-action checks.
A separately booted default-config one-hart guest ran only that 55-check
selection, passing with no skips; it did not run `--dup-reopen`. The host
suite (`make -C tools/host -j8 host-tests`) passed in the same checkout. The
guest harness files were edited during that run, so its result is not tied to
a single complete checkout state.

The debug harness narrowed init to `--dup-reopen` and `--spawn-actions`;
the default harness narrowed it to `--spawn-actions`. In both, the
`test_spawn_actions` wrapper additionally called the existing CLOEXEC exclusion
test. The patches made no other changes. These were not full debug-inject or
syscall-testing gates. They did not test a parent reopening a later descriptor
while an earlier dup is held, and do not establish that inheritance keys are
requested in a single batch.

The debug run was repeated without rebuilding. The first run had no pre-run
hash record; its image identity with the repeat rests on the lack of a rebuild
between them. The kernel/initramfs/config-stamp and harness patch hashes matched
before and after the repeat. The default image's kernel/initramfs/config and
harness patch hashes matched before and after its run. The hashes
below identify temporary artifacts; logs, images and patches are not part of
the repository and may be removed.

| Evidence | Kernel SHA-256 | Initramfs SHA-256 | Harness patch SHA-256 |
|---|---|---|---|
| Focused debug repeat | `3ca5f33ad47acc62e4d1952ee7923703d403b0009c5ef32979f878e1e2e4e4e8` | `470523059b80642cdf51c7c24203161896975624be6724daa5f40ff62b4a75be` | `ab8bff7d8827fc5bcdbd446045c7702ceafacc20959b1241f27eaadefab48fc3` |
| Focused default | `0a571012104c587d861c45debac97f47b0be59ed742c1f1591bc06004a92b4e2` | `be1c2f840ffa40fae412cfe1dae919334fcafd5175676368fa39af33c334df26` | `9c3352e1d9b058e67400a68331832a0110b5bac4b7dce7d960967b9dc518b78a` |

The debug config-stamp SHA-256 is `b0cc89b29ceec6e3cec1a4a7cf65a4c8113e55935795a222275fc4670af08a1a`;
the default `.config` SHA-256 is `77a8d0b442b101a08775da1959f94858a10a9d3db64a4fac8793508f053a1ba9`.
This section does not report a `check-loader-fd-baseline` run.

## Native-Cap Replies

A reply is parsed as a `struct _io_native_hdr` and its capability transfers are
installed only when the client thread opted in with
`thread_ctl(RTMUX_TCTL_NATIVE_REPLY, 1)` before its send; otherwise the reply
bytes are opaque data (a read reply can spell a native header). The opt-in is
per thread, set by the client and read by the replier after the rendezvous. A
client that needs a cap reply must opt in around exactly that request and must
not ask for the cap if the opt-in is refused.

Reply-cap users in the tree: `rtmux_spawn_cap` (`SPAWN_PROC_CAP`, answered by
the proc service in `servers/roottask/proc/spawn.c`) is the only one; it opts in
and fails the call, requesting no cap, if `thread_ctl` refuses. Every other
`_IOMSG_RTMUX_NATIVE` user (`lkl-fsd`, `capfs`, `logger`, `ipc-roundtrip`)
carries capabilities in the request, which needs no opt-in, and answers with
plain data or a status, so none of them uses reply caps. A new server that
replies with transfers must document its client opt-in here.

## Evidence Gate

`make check-capability-abi` runs this document checker and then
`make check-cap-namespace`. The latter covers the live unforgeability,
delegation, transfer, attenuation, revoke, stale-handle, bad-rights,
cross-process thread authority, gated-global-channel, native transfer-bound, and
W|X rejection regressions.
