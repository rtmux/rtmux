# RTMux SMP Contract

This document is the cross-file contract for BKL-less RTMux kernel code.  Local
comments remain the authority for implementation detail; this file states the
rules new code must satisfy before it participates in SMP scheduling, IPC,
interrupt, or sync paths.

## Lock Classes

Lock ranks are defined by `enum lock_class` in `kernel/include/lock.h`.
Numerically lower classes are acquired first.  Nested acquisition must move
from lower rank to higher rank unless the local comment documents an
instance-ordering rule.

| Rank | Class | Scope | Notes |
| --- | --- | --- | --- |
| 1 | `LOCK_CLASS_STOP` | `thread_stop_slock` | Orders a stop request against the thread taking its own pending stop and a continue (`thread_stop_request`, `thread_stop_self`, `thread_stop_clear` in `kernel/sched/dispatch.c`).  The stopping thread holds it from its last look at `TO_BE_STOPPED` until it is off its hart (`unready_release`); a continue holds it around its `ready()`, and `thread_cont` also around its look at the process's stop flags, so a process stop that marks the process and then requests each thread's stop is not undone by a continue that looked before the mark.  A thread whose pending stop is found by a ready path (`ready_default`, `block_and_ready_switch`) is parked without this lock: the path names the thread in its hart's `stop_parking[]` entry before the last look and the store of `STATE_STOPPED`, and a continue, having cleared the flag under the lock, waits for every hart's entry to stop naming it (`thread_stop_park`, `thread_stop_park_wait`).  The STOP rank precedes every lock that the stopping and continuing paths take. |
| 2 | `LOCK_CLASS_TURNSTILE` | sync-chain wait queues | Per-key chains in `kernel/sync/wait.c`; may hand off to scheduler blocking paths. |
| 3 | `LOCK_CLASS_TURNSTILE_OWNER` | owner-held PI turnstile lists | Acquired after a sync-chain lock; dropped before scheduler priority adjustments. |
| 4 | `LOCK_CLASS_SCHED` | per-CPU dispatch | `kdispatch_t` is the per-CPU runqueue state.  Multiple scheduler locks are ordered by stable dispatch address / hart id. |
| 5 | `LOCK_CLASS_TIMER` | timer queues, per-timer `ktimer_t.lock` | Timer queue mutation; `ksys_timer_settime` holds a timer's own lock across its read, deactivation and rearm, taken before `timer_wheel_slock`, and `ksys_timer_info` takes it for its snapshot.  The expiry (`timer_rearm`) and `timer_retire` write a timer's flags and times under `timer_wheel_slock` alone (a settime's own activation also holds the timer's lock), so settime reads the time left in the same wheel-lock hold as its deactivation (`timer_deactivate_remaining`) and info reads the flags and times under the wheel lock inside its own (`timer_snapshot`).  A user timer's lifetime is a reference count (`ktimer_t.refs`): settime, info, destroy and the thread-exit walk take one under `vec_slock` with the lookup, and the last `timer_put` frees the timer, so a destroy never frees a timer another call is using and never waits for its lock.  A destroy first retires the timer (`timer_retire` marks it destroyed under `timer_wheel_slock` and deactivates it), so an activation still to come from a settime holding it leaves it off the wheel, and no expiry or activation that takes the wheel lock after the retirement fires it; such a settime fails with `EINVAL` when it sees the mark.  A fire recorded under the wheel lock before the retirement (an expiry's deferred batch, a past-deadline activation) holds the event by value and is delivered after that lock is dropped, so it can still arrive after the destroy returns.  `vec_slock` ranks after the timer lock and the two are never nested. |
| 6 | `LOCK_CLASS_INTREVENT` | interrupt event queues | IRQ attach/detach and event delivery metadata. |
| 7 | `LOCK_CLASS_PROCVEC` | process vectors | Lookup namespace before channel/connect object locks. |
| 8 | `LOCK_CLASS_CHANNEL` | channel object | Message receive queues and channel scalar state. |
| 9 | `LOCK_CLASS_CONNECT` | connection object | Send-side connection state. |
| 10 | `LOCK_CLASS_SYNC` | `ksync_t` paths | Do not use for new sync-chain code. |
| 11 | `LOCK_CLASS_PROCESS` | process scalar state | Not for vector mutation. |
| 12 | `LOCK_CLASS_THREAD` | thread scalar state | Per-thread fields outside queue ownership. |
| 13 | `LOCK_CLASS_SOUL` | object soul freelists and accounting (`soul_slock`) | Ranked after the object locks held on an `object_alloc`/`object_free` path and before `MEMPART`. Only a free that returns a block to the heap nests `SOUL -> MEMPART`; a grow allocates with `soul_slock` released. |
| 14 | `LOCK_CLASS_MEMPART` | kernel heap | May call into physical allocator. |
| 15 | `LOCK_CLASS_PA` | physical allocator | Leaf after memory partition. |
| 16 | `LOCK_CLASS_CHAN_GATE` | gated global channels' holder records (`channel_gate_slock`) | Leaf: taken at gated create under the channel directory and channel locks, and with no lock held at destroy and on a cap transfer; nothing is acquired while it is held (the pid lookups under it are RCU reads). |
| 17 | `LOCK_CLASS_PRIO_DEFER` | per-hart deferred priority settle list | Leaf: `force_ready` takes it under any caller lock; nothing is acquired while it is held but, with `CONFIG_DEBUG_INJECT`, the `LOCK_CLASS_DEBUG` lock of the busy-return settle sample (`busy_slock`, `kernel/debug/inject.c`). |
| 18 | `LOCK_CLASS_MSG_COPY` | the msg copier's job queue (`msg_copy_slock`, `kernel/ipc/fastmsg.c`): priority buckets of long sends matched with parked receivers (urgent jobs first in each), every job record (`thread_t.copy_job`) and the copier's parking and `pend_loan` word | Leaf: nothing is acquired while it is held but, with `CONFIG_DEBUG_INJECT`, the `LOCK_CLASS_DEBUG` lock of the copier hold fixture (`copier_hold_slock`, `kernel/debug/inject.c`). Taken with no lock held by the matcher publishing a job, by the copier picking and requeueing one and by a channel drain giving one up; under the channel lock by `force_ready_msgxfer` deferring a wake to a job's claim; and after `sync_pi_slock` is dropped, possibly under a sync chain lock, by `prio_apply` reporting a claimed thread's priority change. `chp->destroying` is read under it with an acquire load: both destroy paths store it with release before their drains. |
| 19 | `LOCK_CLASS_SS_REPL` | the sporadic replenishment list (`ss_repl_slock`, `kernel/sched/dispatch.c`): the list `ss_replenish_list`, the earliest due time `ss_replenish_time`, each sporadic thread's replenishment entry, parameters and `org_priority`, and the base priority (`real_priority`) of a sporadic thread | Leaf: nothing is acquired while it is held. Taken by `sched_ss_update` (a blocking or preempted sporadic thread, under this hart's dispatch lock and possibly a sync chain lock, or with none; an expired one only from `resched_default` at kernel exit, with none, which the tick asks for while the budget is spent: never from a `ready()` made inside the thread's own kernel call, whose drop would take the PI and dispatch locks under the caller's and could requeue the thread in the middle of a wait transition), by `sched_ss_adjust` (the replenishment check of `resched_default`, and of the boot hart's idle loop, with none), by `sched_thread` (a change of priority, parameters or policy) and by `sched_ss_cleanup` (a thread leaving the policy or exiting, with none). Every hold is one list walk, at most one entry per sporadic thread, plus a few field stores. The base and `org_priority` (non-zero while dropped: the priority to go back to) change together in one hold, in a drop, a restore and a `sched_thread` alike, so each of them starts from a finished step of the others: a thread blocked or found out of budget before its restore has been applied is charged and dropped again, and a new priority for a dropped thread goes into `org_priority`, the base staying at the low one (or below it). The thread is brought to the new base after the lock is released, since that takes other locks, and always by a step that reads the base afresh: `thread_prio_update_dpp` (priority store, full fence, base read again), or in a drop made under the dispatch lock, where the PI lock cannot be taken, a store that only lowers, a full fence and one more look, which queues the thread for a recomputation at kernel exit if the base has moved. Each writer of the base fences before it reads the priority, so of two steps that overlap one sees the other and none can leave the loser's value. `sched_ss_adjust` raises `ticker_using` on the thread whose priority it restores and keeps interrupts off (a held nesting depth, as `clock_catch_up` does) until it drops it, so the hart cannot be preempted into `sched_ss_cleanup` meanwhile, and `sched_ss_cleanup` waits for it (before the grace period and again after the last unlink) before freeing the thread's schedinfo; no step reads the schedinfo after it has released the lock, but for a charge under the dispatch lock, which clears `sched_locked` (and in `block_and_ready` starts the next activation) before its hart can report a quiescent state. It unlinks the entry before the grace period, so that a due entry does not keep the clock firing through it, and again after it, when no update that saw the policy can still run, to take one put back meanwhile. An update that puts an entry at the head of the list kicks the boot hart (`timer_kick_boot_clock`), so an idle boot hart recomputes the composite idle deadline (which includes `ss_replenish_time`) instead of sleeping past the new time; a running one checks the time at its next tick, as before. An idle system runs no resched, so on SMP the boot hart, whose timer is armed for that time, makes the due replenishments in its idle loop; on a single hart an entry that comes due while it idles waits for the next resched with a thread on the hart, a tick at the latest. That is accepted: a priority change from the idle loop would swap a READY thread with the active one, the idle thread, so none is made there. Until then the thread keeps its low priority, and one between its two priorities that wakes at the same time runs ahead of it; it gets no more than its budget. A hart whose every busy stretch is shorter than a tick can put the replenishment off for as long as that lasts, and while an entry is overdue its idle timer fires every `TIMER_BACKLOG_DELTA_NS`. The clock handler and the idle deadline read only `ss_replenish_time`, one word that is `SS_REPL_NONE` with the list empty, so they never pair a head with another entry's time. Two scheduling changes of one thread do not overlap: see [Scheduling claim](#scheduling-claim). `ready_default` does not check the active thread's budget on any build. |
| 20 | `LOCK_CLASS_DEBUG` | debugger/crash interlocks | Avoid acquiring normal subsystem locks while held. |

`CONFIG_LOCK_DEBUG` records nested acquisitions and rejects rank cycles.  It is
part of the realtime test surface, not optional documentation.  It only catches
an inversion on a schedule that actually runs; `scripts/check-lock-rank.py`
(`make check-lock-rank`, in the default `make check`) complements it by reading
these ranks from `enum lock_class` and statically flagging any nested acquire in
`kernel/` that moves from a higher rank down to a lower one, whether or not that
path executes.  It covers `kspinlock_lock` sites and the `SCHED_LOCK*` wrapper
macros; same-class distinct-instance nesting (the `sync_lock_two` turnstile
pair, dual `vec_slock`, per-hart dispatch locks) is reported on an allowlist
(`-v`), not failed, matching the runtime rule.  It is intra-procedural and
flow-insensitive, so it under-reports (an inversion split across a conditional
unlock is left to runtime `LOCK_DEBUG`) but never invents a false inversion; an
acquire whose class cannot be resolved fails the gate rather than passing
silently.

## Module Lock Map

| Module | Locks taken | Rank order / graph |
| --- | --- | --- |
| `kernel/include/lock.h` | declares `kspinlock_t` and `LOCK_CLASS_*`; takes no locks itself | Defines the global rank graph.  New classes must be inserted with an explicit lower-to-higher nesting reason. |
| `kernel/debug/lock-debug.c` | per-CPU held-lock stack; may use crash/debug paths | Debug state is per-CPU while recording normal locks.  On violation it enters crash/debug handling and must not acquire ordinary subsystem locks after that point. |
| `kernel/include/rcu.h` / `kernel/sync/rcu.c` | RCU-sched epoch plus per-CPU quiescent-state slots; no spinlock in readers | RCU read sections are outside the spinlock rank graph, but they must not block or call scheduler paths.  Writers may wait for readers only after unpublishing pointers. |
| `kernel/sync/wait.c` | sync-chain `LOCK_CLASS_TURNSTILE`; PI owner list `LOCK_CLASS_TURNSTILE_OWNER`; scheduler handoff through block/ready paths | `TURNSTILE -> TURNSTILE_OWNER`; priority recompute drops PI state before taking `SCHED`.  No allocation while the chain lock is held.  Two sync keys must use `sync_lock_two()` for address-ordered chain locking; `CONFIG_LOCK_DEBUG` rejects ad hoc turnstile pairs. |
| `kernel/sched/dispatch.c` | dispatch `LOCK_CLASS_SCHED`; `thread_stop_slock` (`LOCK_CLASS_STOP`) | Local runqueue lock only for same-CPU operations; multiple dispatch locks by ascending hart id / stable address.  `STOP -> SCHED` (and whatever `ready()` takes) on the stop and continue paths. |
| `kernel/time/timer-core.c` | timer object `LOCK_CLASS_TIMER`; scheduler locks for wakeup | `TIMER -> SCHED` only through documented wake paths; do not hold timer locks across unbounded callback work. |
| `kernel/irq/interrupt.c`, `kernel/irq/core.c` and `arch/riscv/trap-handler.c` | `intr_attach_slock` (`LOCK_CLASS_INTREVENT`) for attachment state; scheduler wake path | Every non-interrupt reader and writer of `interrupt_vector` and the level queues (attach, detach, the mask/unmask kcalls, the `interrupt_wait` unmask walk, the thread-exit walk, `_QUERY_INTERRUPT`) holds `intr_attach_slock` from lookup through its last use of the entry.  An attach allocates its entry and any notification reserve before taking the lock (`interrupt_attach_prepare`), admits and publishes under it (`interrupt_attach_commit`, whose only allocation is an `interrupt_vector` growth, `INTREVENT -> MEMPART`), and frees a refused entry after dropping it; mask/unmask nest the raw `intr_slock`. Nothing under it loops on a caller-raised mask count: attach unmasks the level and a TRK_MSK detach drops its masks each in one `interrupt_unmask_count` step, and the `interrupt_wait` walk retakes it per slot. It is dropped before `set_runmask` and before `intrevent_flush`, which frees an entry already unlinked. The trap handler never takes it: it walks the queue through release-published links. Hard-IRQ code does not allocate or block. |
| `kernel/irq/owner.c` | owner `process_t.vec_slock` (`LOCK_CLASS_PROCVEC`) for the per-process interrupt list | Taken alone, around a link, an unlink or one pass of `interrupt_detach_owned`; the release (mask, one queue flush for the whole pass, soul free) runs with it dropped, and a pass that released or moved an entry has drained the handlers for its caller, which flushes only after a pass that changed nothing. Thread teardown walks the process's own list, not `interrupt_vector`. |
| `kernel/ipc/channel.c`, `channel-gate.c` | process vector `LOCK_CLASS_PROCVEC`; channel `LOCK_CLASS_CHANNEL`; connect `LOCK_CLASS_CONNECT`; gate record `LOCK_CLASS_CHAN_GATE` | `PROCVEC -> CHANNEL -> CONNECT`; drop object locks before scheduler block/ready. `PROCVEC -> CHANNEL -> CHAN_GATE` only at gated create. A gated channel's destroy revokes its cap in the processes its holder record names, never by walking `process_vector` unless the record overflowed. |
| `kernel/ipc/message.c` | channel/connect locks plus scheduler locks | Queue mutation under `CHANNEL`/`CONNECT`; state transition through scheduler helpers after queue membership is published. |
| `kernel/thread/lifecycle.c` | process vector `LOCK_CLASS_PROCVEC`; thread scalar `LOCK_CLASS_THREAD`; scheduler locks | `PROCVEC -> THREAD -> SCHED` only for bounded local state changes; teardown does not walk arbitrary foreign queues. `thread_as_slock` (`LOCK_CLASS_THREAD`) guards `thread_t.as_prp` and each address space's borrower list; address-space teardown walks that list and the dying process's own threads, never other processes (see `process_t.as_borrowers` in `objects.h`). |
| `kernel/object/core.c` and allocators | object soul lists `LOCK_CLASS_SOUL`; memory partition `LOCK_CLASS_MEMPART`; physical allocator `LOCK_CLASS_PA` | `SOUL -> MEMPART` (a free that returns a block to the heap), `MEMPART -> PA`; allocator locks are leaf locks and not held across IPC/scheduler state changes. |
| `kernel/debug/*` | debug/crash `LOCK_CLASS_DEBUG` | Crash/debug locks are terminal.  Avoid acquiring ordinary subsystem locks once held. |

## RCU Lifetime Rules

RTMux exposes hot lookup lifetime rules through `kernel/include/rcu.h`.  The
current backend is RCU-sched: read-side sections are compiler barriers, and
writers wait for every other live hart to leave its current kernel call or
publish a later quiescent state.  Quiescent states are recorded at context
switch, U-mode return, dead-thread exit, and idle entry.
`tests/litmus/rcu-sched-qs-publish.litmus` is the RVWMO proof obligation for
turning that accounting into reclamation: a reader's protected load must not be
observed after a writer has seen the reader's quiescent-state store.
On reference-host, run the litmus gate after `eval $(opam env --switch=rtmux-herd)`;
that switch provides the known-good herdtools7/herd7 7.58 toolchain.

Readers:

- Open the read section before loading a pointer from the protected vector.
- Do not block, sleep, call `block()`, or otherwise release the CPU inside the
  section.
- Treat the pointer as valid only until `rcu_read_unlock()`.

Writers:

- Unpublish the pointer first.
- Do not hold a `kspinlock_t` across `rcu_sched_synchronize()`.
- Call `rcu_sched_synchronize()` with interrupts on.  A hart it waits for may be
  in a TLB shootdown, which waits for this hart to take an interrupt.  A kernel
  call starts with them off until its first plain lock pair: a path that takes
  none turns them on itself (`sched_wait_readers`).
- Do not call `rcu_sched_synchronize()` from a hard-RT deadline path.  RCU readers are
  wait-free compiler barriers, but grace-period waits spin until peer harts leave
  their current kernel call or publish a quiescent state.
- Call `rcu_sched_synchronize()` only from teardown, revoke, or other non-deadline
  paths until an embedded-node `call_rcu` queue exists.
- Recycle storage only after the grace period completes.

Hard-RT use:

- RCU read sections are allowed in hard-RT lookup paths because they do not take
  locks, issue atomic RMW operations, write shared state, or block.
- A grace-period wait is bounded only by the longest non-preemptible kernel call
  on any live hart plus scheduling/TCG noise in QEMU.  It is not a hard-RT
  operation.
- Future async reclamation must use objects that embed their callback node and
  run the blocking grace-period wait/free work on non-RT utility harts.  Do not
  add allocation-backed `rcu_head` nodes to kernel hot paths.  A public
  `call_rcu(struct rcu_head *, void (*func)(struct rcu_head *))` API should
  wait until the first object-specific embedded-node user proves the lifetime
  and drain rules.
- For `thread_t` reclamation, the first async form should be object-specific:
  enqueue only after the joiner has been readied, use a `thread_t`-embedded
  SPSC node, and let exactly one background utility worker on a non-RT hart
  perform lookup removal via `vector_rem()`.  Keep the owning `process_t`
  pinned until `vector_rem()`, the RCU grace-period wait,
  `tthread_wait_unpinned(thp)`, the no-`pc_curthread` confirmation,
  `object_free(prp, &thread_souls, thp)`, and any last-thread notification are
  complete.  Opportunistic same-hart or remote-idle draining is not the first
  handoff policy; previous measurements regressed the post-store rows.  Any
  worker still needs explicit queue-drain bounds plus the same RCU, pin, and
  active-thread gates.
- Do not create that worker through the normal `thread_create()` path unless that
  path grows an explicit kernel-worker mode.  Today `thread_create()` prepares
  non-loading processes for U-mode entry and WAAA startup; an RCU reaper must stay
  an S-mode kernel worker.
- A hand-built S-mode reaper trial was rejected before the benchmark
  began: local/reference-host build gates passed, but CPUS=8 QEMU crashed in
  `unready_release()` from `thread_reaper_wait()` with `pc_curthread` NULL on
  CPU 7.  A future worker must first establish the kernel-worker dispatch
  invariant that the running worker is also the hart's `pc_curthread` before it
  sleeps through `unready_release()` or any other scheduler blocking primitive.
- A narrower worker-only trial removed the reclaim queue and crashed even
  earlier: the S-mode worker reached its entry point on CPU 7, but
  `get_active_thread(get_cpunum())` was already NULL.  The required contract is
  therefore a kernel-worker bootstrap/dispatch contract, not only a queue
  wakeup contract.
- The S-mode worker scaffolding these trials used (`kernel_thread_create()`,
  `unready_release_and_exit()` and the `kernel_thread_checkpoint()`
  continuation save) had no live caller and was removed.  A future worker
  needs all three again: a constructor that queues through `ready()`, a sleep
  that enters `kernel_exit()` at once, and a save of the S-mode continuation
  into `thp->reg` (S-mode traps return from a stack frame and leave it stale).
- The first live worker is intentionally narrow: it runs only after the exiting
  thread has woken its joiner, removed itself from `prp->threads`, and completed
  CPU/name cleanup.  It owns only the RCU grace period, thread-pin drain,
  no-`pc_curthread` confirmation, `object_free()`, process notification, and the
  temporary process pin release.

Implementation constraints:

- Per-hart RCU-sched quiescent-state and waiter fields live in `struct pcpu`.
  Do not move them back into compact `PROCESSORS_MAX` arrays; frequent QS
  publication would make every hart write different words in the same cache
  line, forcing cache-line ownership to bounce between harts.
- `rcu_sched_quiescent()` first checks whether this hart has already published
  the current epoch.  If so, it returns without rewriting the per-CPU QS slot.
  Otherwise it release-stores the new QS epoch; waiters acquire-confirm matching
  QS epochs.  Epoch advances are rare relative to syscall exits, context
  switches, and idle entries, so this is the main hot-path fence bypass.
- `rcu_sched_advance()` relies on `atomic_add_value()`, which is
  `amoadd.w.aqrl` on RISC-V.  The `.rl` half keeps earlier unpublication stores
  before the epoch advance, so do not add a redundant `cpu_smp_mb()` before the
  AMO.
- `rcu_sched_synchronize_detail()` must publish `pc_rcu_waiting = 1` before the
  Store-Load fence.  The waiter store is a release publication because peers
  treat `pc_rcu_waiting != 0` as a quiescent shortcut.  The following
  `cpu_smp_mb()` is still the Store-Load ordering point before this CPU scans
  peers and possibly advances the epoch.
- The final `in_kcall_dec()` zero transition keeps a full fence before the
  release-store zero.  This is the quiescent-state publication for readers
  leaving a kernel call.
- The pre-wait peer scan is single-pass and uses acquire loads.  The wait loop
  uses relaxed loads for repeated negative checks, with acquire confirmation
  only when a peer appears to be waiting, outside a kernel call, or already
  published at/after the target epoch.  The acquire confirmation belongs at the
  quiescent decision point, not every spin iteration.  Exponential backoff may
  be added only as a measured contention reduction on top of this relaxed-probe
  pattern; it must not remove the final acquire confirmation.
- RCU spin waits use the raw RISC-V PAUSE hint encoding so older assemblers can
  build the tree without recognizing the `pause` mnemonic.
- Do not use `pc_idle_thp` as an RCU-sched quiescent shortcut.  Idle code may
  run deferred kernel work before publishing its explicit idle-entry QS, so
  grace-period waiters must rely on the confirmed zero `in_kcall` transition
  or a later published QS epoch.
- Do not add an expedited RCU IPI until the receiver-side operation is specified
  here as bounded trap work.  The sender must publish the request before the IPI,
  the receiver must acquire the request before acknowledging, and reference-host QEMU
  measurements must show lifecycle p99 improvement without adding interference
  to isolated RT harts.  The sender may target only harts that remain
  non-quiescent for the requested epoch, and must skip isolated RT harts already
  executing in U-mode because they are quiescent for kernel RCU-sched.
- A sleeping RCU grace-period wait needs an explicit wait queue and a
  peer-QS-publish wake source.  It may be used only by sleep-safe callers after
  a short bounded spin phase; hard-RT deadline paths must still use async
  reclamation rather than blocking on the grace period.
- Grace-period batching must enroll a writer before the shared epoch advances.
  A writer that unpublishes after an epoch is already active cannot assume that
  epoch covers readers that observed the old pointer.
- `rcu_assign_pointer()` is a publish operation, not a full synchronization
  point.  On RISC-V it uses a store-release fence before the pointer store so
  object initialization is visible before publication without imposing a full
  `fence rw, rw` on later loads.

Priority-inheritance work must not dereference an owner thread after its RCU
read section closes unless another lifetime rule pins it, such as an owning
spinlock or an explicit reference.

| Object family | RCU instance | Read-section bound | Lifetime beyond `rcu_read_unlock()` |
| --- | --- | --- | --- |
| `kernel/include/rcu.h` RCU-sched backend | each declared `rcu_t` instance | `rcu_read_lock()`/`rcu_read_unlock()` are compiler barriers; context switch, U-mode return, dead-thread exit, idle, and the final `in_kcall_dec()` zero transition mark quiescent states. | No object lifetime is extended after unlock; writers free only after `rcu_sched_synchronize()` from a non-deadline path. |
| Process vector lookups | `process_rcu` / vector publication paths | Enter before loading the vector slot, exit after copying the pointer fields needed for the operation. | A later dereference needs `vec_slock`, a target object lock, or a future ref/pin API. |
| Channel/connect `rcvid` lookup | `connobj_rcu` | Enter before decoding and loading `channel_t`/`connect_t`; exit only after the object lock or queue membership pins the object. | `chp->lock`/`cop->lock` plus queue membership pins message-path objects; destroy waits for the grace period. |
| Sync owner lookup for turnstiles | `tthread_rcu` or replacement thread pin API | Enter before resolving `(pid, tid, generation)` to `thread_t *`; exit after acquiring an explicit thread pin or while the owner field is still protected by the chain lock. | Turnstile PI must add `tthread_pin()`/`tthread_unpin()` before using owner pointers after lookup. |
| Debug/proc snapshots | relevant object RCU plus local copy | Snapshot under read section, then format copied scalar data outside. | Debug output must tolerate stale/missing names and never extend lifetime by pointer reuse alone. |

## Connection Reference Count

`connect_t.links` counts client references: one per client fd slot plus one per
sender that is blocked on, or about to publish itself on, the connection.  It
reaches 0 exactly once.  `ksys_msg_sendv` takes its reference with
`connect_link_get()` (a compare-and-swap that fails on 0) right after the lookup
and before the sender is linked on any queue; a send that does not block drops it
again.  `ksys_connect_detach` hides the fd slot under `vec_slock`
(`vector_hide`: no lookup finds it, and no attach is given its coid), wakes the
threads blocked on the coid with a checkpoint after each, and only then frees
the slot and drops through `connect_client_drop()`.  The slot belongs to the
detaching thread meanwhile (`thread_t.detach_cop`): a call restarted at a
checkpoint goes on with it, another detach of the coid fails with `EINVAL`, and
a thread killed or cancelled first finishes the detach on its way out of the
call (`connect_detach_complete`), with the same checkpoints: a pending
preemption stops it in its special return, which goes on from there when the
thread runs again.  A checkpoint of either also gives way to a reschedule
posted on the thread (`RESCHED_POSTED`), which is how a wake of a
higher-priority thread on its hart, one of its own wakes included, asks for the
hart; the special return marks the thread (`RTMUX_ITF_SPECRET_YIELD`), and the
kernel exit takes it before it calls the special return again.  A
thread a debugger moves out of the call keeps the coid hidden until its next
`ConnectDetach` (which finishes the old one first, with checkpoints), its kill
or cancel, or its exit; an exit that has stamped such a thread dead finishes it
with no checkpoint, one walk of the threads (and of the virtual threads, for a
network connection) per thread so moved.  Each wake of a sibling names the
wait it looked at the same way as the drain below (`force_ready_wait`).  A
reply wait on a channel created with `CHF_UNBLOCK` is not ended by the detach:
the server gets an unblock pulse and the wait ends when it answers, as for any
other unblock of such a wait.  The last step of a network
connection's detach by the remote IPC service, which ends the reply waits of
the server's threads on it and then tells the service, has the same
checkpoints: one that stops records the server thread it is at and the lowest
priority ended so far, and drops its pin on the service channel; the run that
goes on looks the service and the connection's channel up again, and the
service is told once the walk is whole.  Every run goes on only with the service
registration the connection was attached under (`remote_ipc.gen`, recorded at
the attach in `un.remote.sgen` under `vthread_slock`): a service destroyed and
registered again since, before the detach or during one of its stops, is told
nothing of the old one's connection, whose destroy drains its own queue.  Such a
connection carries nothing to the new service either (`remote_ipc_current`,
under `vthread_slock`): the service's send on it for a virtual thread and a
forward from its server fail with `EREMOTE`, so no reply wait for it can reach a
queue that its detach no longer drains.  Before the walk the detach closes
forwarding on the connection under the service channel's lock
(`connect_t.net_detached`), the lock a forward queues its reply wait under
(`remote_ipc_send_on`): a forward queued before is visible to the walk, and one
queued after ends its own wait with `ESRCH` and does not tell the service.  A
forward publishes its reply wait under `WAIT_PENDING`, set with a fence before
the state, as a local send does, so a wake that reads the wait before it is
queued waits for the queue instead of unlinking a thread not yet linked.  Each
server thread's wake names the wait it looked at by the thread's wake count,
read before its state and connection (`force_ready_wait`), so a wait a reply or
a timeout ended meanwhile is not followed into the next one.  Because every
sender is counted before it is visible, the party that sees the last drop is
unique: the detaching client, or the reply-side drop of the last blocked sender.
A sender that looked the connection up before the last fd was closed either wins
the race (its reference makes the client's drop not the last) or loses it and
fails with `EBADF`.  A send that looked the coid up before a detach hid it, and
is published only once the detach's wakes have passed it, ends itself with
`EBADF`: its lookup leaves the coid in `thread_t.send_coid` under the
`vec_slock` the detach hides the slot under, the detach's wakes mark it there,
and the send takes it back with an exchange after the fence that follows its
publication, so either the send sees the mark or the wakes see the sender
(`send_detach_recheck`).  The wakes read the mark and then take an acquire
fence, their compare-and-swap acquires also when it fails, and a lookup stores
the mark with a release: what they read is the exchange or a later lookup's
mark, both after the publication, so their loads of the thread's state that
follow see it.  The wake count that names the wait is read with an acquire after
the mark and before the state, so it is never older than the wait the mark
shows.  The send's own wake treats a `CHF_UNBLOCK` reply wait the same way.  A
coid detached and attached again meanwhile, to the same connection or another,
does not let the send stand: it was made on the attach that is gone.  A virtual
thread's send on a network connection is ended the same way, by taking it out of
the virtual thread vector as the detach's own loop does (`detach_vthread_end`).
Both go by the coid the service sent on, which the send records in the virtual
thread (`un.remote.coid`), not by the remote thread's coid in the description
the service passes (`_vtid_info.coid`).  A virtual thread has no wake count, so
the recheck names the send by the identity it records (`un.remote.send_gen`, the
`req_gen` of the service's call): a later send for the same virtual thread is
left alone.  The detach's wakes also end a receive on a global connection's
coid, which has no recheck; no receive blocks there today (`ksys_msg_receivev`
refuses an id that is not a channel with `ESRCH` and a global channel with
`ENOSYS`), and one that did would have the same window.  A read, write or event
delivery forwarded to the remote IPC service takes its reference the same way
(`remote_ipc_send`) and fails with `ESRCH` instead.  It first waits out
`WAIT_PENDING` on the virtual thread: a hand-off to a waiting receiver readies
the receiver before the send names its connection.  A reply, an error and a
channel destroy end a virtual thread's send under its channel's lock, where
`force_ready()` ends it too, so only one of them does; a reply that lost fails
with `ESRCH`.  Every client-side last drop clears `cop->process` (a release
store) before any notice: an fd close, a send that did not block, and the drop
of a sender's reference when process exit kills it all go through
`connect_client_drop()`.  Only a drop that frees the connection itself (its
channel already destroyed, so nothing can look it up) keeps the client, for the
limits the free returns it to.  The reply side's last drop (`connect_detach`)
clears it before a notice, or unpublishes and frees the connection.  The client
process can be freed once its last reference is gone, so a connection that
outlives it names no client: `lookup_rcvid`, `ConnectClientInfo` and
`MsgKeyData` on its scoid or rcvid fail with `ESRCH` instead of reading the
freed process.  The last drop of a `CHF_DISCONNECT` connection then sends the
disconnect notice, after which the server's `ConnectDetach` of its scoid frees
the soul; the clear is ordered before the notice is queued, so a server that has
the notice finds the scoid naming no client.  A connection whose channel is
already destroyed is freed by the dropping client.  Any other last client drop
leaves the soul to channel destroy or process exit.

### Who frees a server connection

The last client drop and the server's channel destroy decide who frees a
connection of a local (not `RTMUX_FLG_CHF_GLOBAL`) channel with no common lock,
so each side checks for the other.  Global channels keep their connections on
the channel's `cons` list instead, under the channel's lock: an attach inserts
with the lock held and tests `destroying` under it (`ESRCH`), the destroy takes
connections off and clears their channel one per hold, and the last drop
(`connect_global_drop`) takes a connection off under the same lock before it
frees it.  The `cons` list and a master's chain of virtual connections (below)
are linked both ways (`connect_t.prev`), so a drop takes its connection off in
constant time: clients set both lengths, and each lock holds interrupts off.
For local channels:

- Channel destroy (`chancon_release`, for `_channel_destroy` and
  `ksys_channel_destroy`) unpublishes the chancons slot under `vec_slock`.  With
  `links` 0 it frees.  Otherwise it stores `cop->channel = NULL`, issues a full
  fence, re-reads `links`, and frees if it is now 0.
- The last client drop drops `links` and, on the drop that reaches 0, issues a
  full fence and reads `cop->channel`: `connect_client_drop` for an fd close or
  a send that did not block (it drops `links` itself), or `connect_detach`,
  which the reply side calls once its own `connect_links_drop()` was the last.
  NULL means the destroy has run: it frees, a remote (`COF_NETCON`) connection
  included.  A failed send in `ksys_msg_sendv` frees too, after closing its
  lookup window, since nothing else will once it has won the claim.  A channel
  still set leaves the free to the server: a `CHF_DISCONNECT` channel gets the
  notice, and the server's `ConnectDetach` of its scoid, or the destroy's
  re-read, frees it; for any other channel `connect_detach` removes the slot
  itself (below), and `connect_client_drop` leaves it to the next attach to the
  server, the destroy or process exit; a remote connection, which gets no
  notice, is left to the last two.
- A virtual connection (`COF_VCONNECT`, another quality of service on the same
  server connection) holds a reference on its master, taken only while the
  master's `links` is not 0 (an attach otherwise searches again), and has no
  server slot of its own.  Its last drop unchains it under the master's lock,
  frees it and gives the reference up; the drop that takes the master's `links`
  to 0 runs the protocol on the master.  The destroy runs it on the master too,
  after clearing the channel of every connection on the master's chain.
- The two fences make a store-buffering pair: at least one side sees the other's
  write.  Both can, so both frees go through `connect_reap_claim()`, an atomic
  exchange on `cop->reaped` that exactly one caller wins.
- The reply-side drop of a connection whose channel wants no notice removes the
  server's slot itself; it removes it, and frees, only while the slot still names
  the connection.  A channel destroy or a server `ConnectDetach` that removed it
  first frees the connection instead.

- The next attach to the server (`connect_reclaim_dead`, before it takes the
  vec_slocks) reaps the connections of no-notice channels that no client
  references. `connect_client_drop` only counts itself in the server's
  `reclaim_gen`.  While that differs from `reclaim_idle` the attach looks at
  64 slots from where the last scan stopped (`reclaim_at`) and removes up to
  eight under `vec_slock`, only while a slot still names a connection of a
  local channel without the notice, with `links` 0.  A pass over every slot
  (`reclaim_cover` counts the slots covered) that finds no more, and began
  after the drops up to `reclaim_pass`, sets `reclaim_idle` to that count; a
  drop since is counted past it and starts the next pass, so none is lost to a
  scan that stopped short.  Each reaped connection is claimed, taken off the
  server's limits as a channel destroy frees it, and freed after a later grace
  period (`rcu_sched_defer`).  Once four are waiting a reclaim pass starts one
  and waits for it up to 50 us (`rcu_sched_try_synchronize`); the budget is
  per pass, and an attach that restarts (`CONNECT_ATTACH_AGAIN`) makes a
  second pass with a budget of its own.  If a hart held in a long kernel call
  keeps the grace period from ending, the records go back to wait for any
  later grace-period wait (`rcu_sched_abandon`), so while fewer than 64 wait
  no attach waits out the held hart.  Those records are freed only when some
  later grace-period wait takes the list (another attach's reclaim, a channel
  destroy, a thread or process teardown); on an idle system that may be long
  in coming, as it already was for the three that wait below the threshold.
  With 64 or more waiting the attach waits in full for the grace
  period it started (`rcu_sched_finish`) and frees the records its take found
  on the list.  64 is an advisory threshold, not a bound: it is checked after
  the claim, so attaches on several harts at once each add their batch past
  it, and another hart's wait may have taken the list first and then given it
  back, so the attach that waits need not free its own batch.  A thread
  teardown whose grace period outlasts its wait keeps the records it took
  with the queued reap, and `thread_reap_poll` runs at most eight of them per
  poll once that grace period ends, as an idle hart runs the poll with
  interrupts masked; a reap stays queued until its records have all run.  A
  close or an exit waits for none.  A client that attaches and
  detaches in a loop therefore leaves its last connection and up to a few
  reaped ones awaiting their grace period (without the reap the loop fills the
  server's chancons and the connection pool: a client was refused after 8400
  to 12900 cycles).  A reaped scoid is free for the next attach, and a
  notification the client queued before its last detach may still carry it: a
  server that needs a client's connection by its scoid asks for the notice.
  `tests/spin/channel-teardown-drop.pml` has the reap as actor A, with
  controls for the grace period and the slot ownership.

The side that loses the claim still touches the connection after the winner may
have started its free.  That is safe because `connect_soul_free()` runs
`rcu_sched_synchronize()` before `object_free()`, and neither loser reaches a
preemption checkpoint between first loading the connection and its last access:
the destroy's slot iteration (`chancon_release`) ends before its
`KSYS_PREEMPT`, the client drop runs inside its `connobj_rcu` section, and
`connect_detach` and the failed send run within one kernel call.  `make check-channel-teardown-race` model-checks the protocol
(`tests/spin/channel-teardown-drop.pml`), with each part of it removed in turn
as a control; `tests/litmus/conn-teardown-sb.litmus` checks the fence pair.

### Process-exit kill of a reply-blocked client

`kext_exit_destroy_threads` second pass kills a client still in `STATE_REPLY`
or `STATE_SEND` (its server is not the caller, or has not replied) by unlinking
and marking it dead itself rather than through `force_ready`.  It follows the same rule: unlink from the queue under
`chp->lock`, after the `WAIT_PENDING` spin and with the state, `blocked_on` and
`MSG_DELIVERY` rechecked under the lock (a claimed thread belongs to its claimer
and is left to `thread_destroy`); clear the server's `client` back-reference and
the client's `args.ms.server` in the same lock window, because the server's next
receive stores through `client->args.ms.server`; then drop the link.  A
`STATE_SEND` client is on the priority-list `send_queue` (`pril_rem`), a
`STATE_REPLY` client on the plain `reply_queue` (`LINKPRIL_REM`).

Two more rules keep a dead thread off every queue.  The `WAIT_PENDING` spin comes
before `blocked_on` is read (here and in the `STATE_REPLY` and `STATE_SEND` arms of
`force_ready`):
`block()` zeroes `blocked_on` while the sender is already linked, so a read ahead
of the spin sees a transient NULL, takes the "exchange already completed" path,
and the thread is destroyed while still linked.  And the `STATE_DEAD` stamp is made
in the same `chp->lock` window that rechecked the state and unlinked the thread,
never from the lock-free state read at the top of the loop: that read is stale by
the time of the store, and a thread that has since moved on (to a receive queue,
say) would be left dead and linked.  A thread the pass could not unlink is not
stamped; it goes through `thread_destroy`, whose quiescence gate and
`force_ready` already handle it.  Separately, `force_ready_msgxfer` loads each
hart's `get_active_thread()` once: the slot clears to NULL when that hart blocks
into idle, so testing it and then calling the accessor again can fault.  The
server's `client` link and the client's `args.ms.server` are cleared by the
server's receive as two separate stores, so a `force_ready` of the client may see
the pair half-cleared; it clears the server's link with a compare-exchange against
the client and does not treat the half-cleared state as corruption.

A blocking hart clears the `blocked_on` of the thread it blocks while no other
hart can wake that thread yet.  `block_release` (the mutex, condvar and
semaphore waits) drops the wait's chain lock as soon as the hart has switched to
its next thread, and `block_current` (`block()`) publishes the switch in
`mark_running`; from then on a waker on another hart may ready the thread, which
can run there and queue a send before the blocking hart is done.  The clear that
ends the old wait is therefore made before the chain lock is released, and in
`block_current` before `mark_running`: made after, it erased the new send's
connection and left a sender on `send_queue` that no receive can take (the
receive's NULL `blocked_on` rollback restarts on it for good) and no unblock can
end.  (The sporadic-server accounting is made before the switch in both: in
`block_release` before it drops the chain lock, so no peer can ready the thread
first, and in `block_current` while the thread is still this hart's current
thread, where a thread already readied is not charged.  That one is accepted as
no block: its wait ended before its hart switched away from it, so it has not
left the processor, as a wait that finds its event there does not.  It adds no
replenishment and does not count towards `ss_max_repl`; the time it ran is taken
from its budget all the same, so a spent one drops it at the next check.  Two
wakers can do this.  An interrupt on the thread's own hart marks no new
activation (`sched_ss_queue`): what was consumed stays counted in the activation
that goes on, and the next charge gives it back a period after the start of that
one.  (`block_and_ready` charges its thread before it looks for the next one, so
it starts the thread's new activation with the charge.)  A waker on another hart
waits for the switch (`ready_wait_switch_out`) and readies the thread unswitched
only when the hart has not made it within 100 microseconds.  It cannot tell
whether that hart has charged the block already, so it marks a new activation, as
for any other wake.  If the block was not charged, the budget stays lower by what
was consumed before it until the next charge, which refills the budget whole a
period after the new activation: the thread can run out that much earlier once,
and never gets more than its budget.)  The
`block release` cases of
`tests/userland/reply-claim.c` (mode `reply-claim`) hold the blocking hart in
that window (`INJECT_OP_STALL_BLOCK_RELEASE`) until the woken thread is queued
and then check its `blocked_on` (`INJECT_OP_BLOCK_RELEASE_SENDER`).  With
`CONFIG_DEBUG_INJECT`, a receive that still meets a claimed sender with a NULL
`blocked_on` prints a `blocked_on tripwire:` line naming the newest traced
write (`IPC_BLK`) that left it NULL.

It then ends the server's request loan of that client: `thread_client_departed`
(link compare-exchange, loan end) is the primitive a departure uses, called by
`force_ready` and `ksys_msg_current`.  The receive does not call it: it
publishes the client, installs the loan (`thread_lend_msg`) and then calls
`thread_end_orphan_loan` (`ksys_msg_receivev`; `msg_current_take` does the
same when `MsgCurrent` names a new client).
Since the loan is installed after the client is published, the two sides meet
through a store-buffering handshake: the receiver stores the loan, fences and
re-reads the client (`thread_end_orphan_loan`), and `thread_client_departed`
stores the cleared client, then fences and re-reads the loan word through the
same `thread_end_orphan_loan`.  With both fences
at least one of them sees the other's store, so a loan installed after its
client left is always ended by one of them.  A loan-generation bump by the
departing client cannot replace the fence: a notification lend or a REPLY
propagation bumps the generation too, so a loan install failing on it could not
tell a departed client from a busy server.

The debug-inject loan-context test times out clients on a two-server reply chain
eight times. It counts settles on idle harts and checks that interrupts are
disabled there. With two or more harts it then repeats the timeout with the
case's threads kept off the boot hart and an idle hold (`prio-settle-hold`) that
keeps the boot hart dispatching nothing once the timeout queues the settle
there, so only the idle loop's own settle can end the loan; it checks that at
least one hold began and that the settle ran during it. Both four-hart parallel
TCG and instruction-clock TCG passed with lock debugging enabled. Across five
alternating paired loops of one million iterations, the full RISC-V departure
fence added 1.93 to 2.07 ns per iteration in the instruction-clock model (shift
1). This measures the additional instruction in that model. Parallel TCG showed
host scheduling noise, including a negative paired delta. Hardware latency
requires a board measurement.

The priority settle and the chain walk do not run here.  When the departure
ended a loan, `force_ready` only queues the server on its hart's list, unless a
hart's list already holds it (`thread_prio_defer_settle`, under the leaf lock
`LOCK_CLASS_PRIO_DEFER`); `kernel_exit` on the hart holding it settles that list
before the hart resumes or idles, in thread context, and follows the chain a
blocked server waits in.  A server woken while its settle is still queued, or
popped and not yet made (`prio_defer_owed` counts both until the settle ends),
is marked by the wake (`thread_note_wakeup` sets `RTMUX_ATF_PRIO_SETTLE`), and
its own `kernel_exit` takes it off the list, in constant time through the link
that points at it (`prio_defer_pprev`), and recomputes its priority
(`thread_prio_settle_own`), so it does not return to user mode at the priority
of the departed loan while the hart holding the list is still busy.  A departure
not ordered before the wake is settled by the hart that queued it, as before.
An interrupt taken in the idle loop's wake window returns to the idle loop
without passing `kernel_exit`, so on SMP the idle loop settles the list too,
with interrupts off, before its final re-pick and `wfi`
(`idle_settle_deferred`).  The loan-end store precedes the list lock's release
and the settle pops under the same lock, so it reads the store; a departure that
finds the server already queued adds nothing because the settle has not popped
it.  `thread_destroy` takes a queued server off the list after the RCU drain and
before the pin wait, so no entry outlives its thread and a settle in progress
holds a pin the destroy waits out.

### Unblock notification of a reply-blocked client

When `force_ready` aborts a `STATE_REPLY` client whose channel has `CHF_UNBLOCK`
(a REPLY timeout, a signal), it does not unblock the client: it queues one
`_NOTIFICATION_CODE_UNBLOCK` for the server and leaves the client reply-blocked
until the server replies.  The notification is sent once
(`ITF_UNBLOCK_QUEUED`).  A multi-threaded server can therefore receive it on one
worker while another worker is still dispatching the original request, before
that request has parked the client; the notification handler then finds nothing
to unblock and the client is never woken (a `sem_timedwait` on a named semaphore
hung this way, `CPUS=1`, when the deadline expired in the window between the
server's receive and its queueing of the client).  Two rules close it:

- The kernel stores `FLG_THR_UNBLOCK_REQ` (visible to the server as
  `RTMUX_MI_UNBLOCK_REQ` in `msg_info`) before the notification is delivered, not
  after, and clears it if delivery fails.  A server that sees the notification
  therefore always sees the flag.
- A server that parks a client for a later reply must, under the lock that its
  unblock handler also takes, check `RTMUX_MI_UNBLOCK_REQ` before queueing and
  fail the request with `EINTR` instead of queueing when it is set.  Either the
  unblock handler runs second and finds the queued client, or the park runs
  second and sees the flag.  `servers/roottask/path/namedsem.c`
  (`sem_service_read`) follows this; other servers that park clients (those with
  an `unblock` handler) need the same check.

One REPLY timeout does unblock the client at once: roottask's own, armed with
`RTMUX_TIMEOUT_NO_UNBLOCK` (refused with `EINVAL` from any other process). It
passes `_FORCE_NO_UNBLOCK`, so the client leaves the reply queue with
`ETIMEDOUT` as if it had died, and the server's later reply, error, read or
write on the `rcvid` finds no request (`ESRCH`), or a later request under the
same `rcvid` that it must not reach (the request identity above). Roottask
arms it for each read it makes to fill a file mapping
(`servers/roottask/sys/proc-read.c`, `proc_read_wait`: 200 ms, and 400 ms for
a one-page retry, `PQ_READ_WAIT_MAX_NS` in `docs/assumptions.md`): a file server
that holds the answer to that read used to hold the exit of the mapping's
process with it. The limit of the request identity applies to such a late
answer: a server that parks a read and answers it from another thread later
can still deliver it into a later read of the same roottask thread on the same
connection that it has parked too. The servers whose files roottask maps
(romfs, lkl-fsd, the boot cpio) answer a read from the thread that received
it.

### Reply timeout of a queued sender

A sender that blocked in `STATE_SEND` before any receiver waited has its REPLY
timeout armed by the receive that takes it (`ksys_msg_receivev`), on the
receiver's hart. The receive arms it after the sender is on the reply queue in
`STATE_REPLY` and before it drops its `ITF_MSG_DELIVERY` claim, with the channel
lock released around the arm because `LOCK_CLASS_CHANNEL` ranks above
`LOCK_CLASS_TIMER`. While the claim is held a reply on another hart restarts
and any other wake, the timer's own included, is deferred to the claim, so no
wake can end the wait between the arm's look at it and the timer's activation;
the receive then takes a deferred wake over, which stops the timer. Armed after
the claim was dropped, a reply could end the wait first and leave an active
timer on a thread that had moved on, which its next `__timer_timeout()` met as
an active timer and crashed on. The reply-claim regression
`timeout_start_wake_race` holds the arm open with a debug-inject stall and
replies meanwhile.

## Message Bridge Bits

`msg_send()`, `msg_receive()`, and `msg_reply()` use per-thread bridge bits and
hardware fences to close cross-CPU state-transition windows.  The rule is:
publish queue membership and thread state, execute `cpu_smp_mb()`, then clear
the bridge bit.  Wakers that spin on the bridge bit must execute the matching
fence before trusting queue links or thread state.

Do not replace this with lock-free pointer reads unless the replacement states
the publish, observe, and lifetime points with the same precision.

`tests/litmus/ipc-wait-pending-mp.litmus` (gate: `make check-ipc-litmus` /
`scripts/check-ipc-litmus.sh`) is the RVWMO proof obligation for this handshake:
it models the waiter's publish-fence-clear and the waker's spin-fence-read and
proves the lost-wakeup outcome (waker sees the bridge bit cleared but reads
stale state) is unreachable.  A paired `-nofence` control removes the two
ordering `cpu_smp_mb()` fences (the waiter's publish fence before the clear and
the waker's fence after observing the clear) and must show the same outcome
becomes reachable, so the gate also proves those fences are load-bearing, not
accidentally passing.  The waiter's post-clear store-buffer drain fence is a
liveness concern and is outside this stale-state proof.

Two CBMC harnesses (`make check-ipc-cbmc` / `scripts/check-ipc-cbmc.sh`) cover
the sequential resource and authority safety the litmus cannot: `ipc-pool-pairing`
model-checks the soul freelist alloc/free pairing that backs the IPC message
pools (no double hand-out, no double free, freelist integrity, no leak), and
`ipc-cap-authority` model-checks the `cop != object` check/use recheck in
`connect_lookup_in` (only the capability-authorized connect_t is ever used;
a slot reused by a concurrent revoke cannot be reached through a stale
capability).  Each harness also builds under `-DPLANT_BUG` and must fail, so the
green result cannot come from vacuous assertions.

A Z3 SMT model (`make check-cap-smt` / `scripts/check-cap-smt.sh`,
`tests/smt/cap-algebra.smt2`) covers the capability rights/revocation algebra of
`kernel/cap/table.c` at the spec level: rights attenuation, same-table
delegation shares the revocation group, cross-table transfer mints a fresh
(nonzero, not-live) group, an unpinned revoke kills the whole group, and
independent roots stay isolated.  Each invariant has a reachability check (`sat`)
and a negation check (`unsat`), and a planted-bug companion breaks each operation
and must go `sat`, so no invariant passes vacuously.  It is a spec-consistency
model of the group/rights/revoke shape, not a full cap-table proof (generation
stale-handle rejection, `pin_count` lifetime, and delayed destruction are out of
scope).

A second Z3 model (`make check-srr-pi-smt`, `tests/smt/srr-pi-safety.smt2`)
covers the N-hart SRR + bounded-PI safety invariants: no priority leak (deboost
returns to base), a boost never lowers the owner below its waiter, the PI walk
is bounded (a cycle or over-deep chain stops it), no thread runs on two
harts, and no transition acts on a stale (recycled) receiver.  Each invariant
maps to its concrete function, linearization point, and covering `rt-check` /
`CONFIG_LOCK_DEBUG` probe in the section 13 refinement table in
`docs/pi-pc-design.md`.

A third Z3 model (`make check-lifecycle-smt`, `tests/smt/lifecycle.smt2`) captures
the object-lifecycle teardown contract as an inductive transition system: a dead
process holds no threads, channels or caps; a zombie has no threads; `nfds`
counts client attaches only (server-side `scoid` slots do not) and never
underflows; `connect_t.links` equals its holders and stays non-negative;
`blocked_on` is set iff the thread is blocked and never names a freed
connection; an rcvid pairs with a blocked sender of the owning process (a contract
for the callers of `lookup_rcvid`; the generation is a model abstraction).  It
records the invariants three fixed teardown bugs violated (9717d81c,
95b4205a, 3607e29a).  It is sequential contract capture, not a live-race gate:
refcount atomicity, RCU lifetime and memory ordering stay with CBMC, litmus and
runtime tests, and several invariants hold by construction of the sequential
steps (see the gap notes in the model header).  The gate also mutates the real model in place and requires an
invariant to flip, and checks that the planted file shares its operations.

Two Spin temporal models (`make check-temporal`, `tests/spin/`) cover the
liveness the SMT and litmus models cannot: `ipc-rendezvous.pml` proves the SRR
rendezvous makes progress (a sender and receiver never both block forever with a
partner available, because of the under-lock re-probe), and `pi-walk-terminate.pml`
proves the PI boost walk terminates over any wait-chain shape (`EOK` at an
unblocked owner, else a stop at the cycle or the cap).  Each has a committed non-vacuity witness: with
the guard removed (`-DNO_REPROBE` / `-DNO_GUARD`) the property is violated, so it
is falsifiable, not vacuously true.

The wait-for graph is covered separately by `docs/ipc-deadlock-freedom.md`
(`make check-ipc-deadlock`): blocking server-to-server sends follow a strict send
rank table, a Spin model finds no deadlock over it, and a planted cyclic graph
must deadlock.

### Barrier audit

Every hardware barrier on the IPC fast path and the userland driver shared-ring
paths, with producer, consumer, protected data, required ordering, the fence
actually used, and whether it is narrowable.  A full `fence rw,rw` is kept only
where a narrower form is not proven equivalent, is dictated by the hardware
interface, or where narrowing has no measured payoff (`measure or revert`
applies before trading the uniform `cpu_smp_mb()` macro for a bespoke fence).

| Barrier (site) | Producer to consumer | Protected data | Required ordering | Fence used | Narrowable? |
| --- | --- | --- | --- | --- | --- |
| WAIT_PENDING publish (`kernel/ipc/fastmsg.c` 985 reply, 1123 send, 1983 receive) | blocking waiter to waker | waiter `state`, `blocked_on`, queue links | data stores before the bridge-bit clear (StoreStore) | `cpu_smp_mb()` before `ITF_CLR(WAIT_PENDING)` | yes to `fence w,w`, proven RVWMO-safe by `ipc-wait-pending-mp-weak.litmus`; not applied (no measured win, shared macro) |
| WAIT_PENDING observe (`fastmsg.c` 701, 1295, 1612, 2038; `kernel/ipc/notification.c:164`; `kernel/sched/dispatch.c` 1146 receive, 1179 send in `force_ready()`; `kernel/ipc/message-core.c` `remote_ipc_send_on()`) | waker to waiter | same waiter state, read after the spin | bridge-bit load before the state loads (LoadLoad) | `cpu_smp_mb()` after the WAIT_PENDING spin | not proven: several of these sites also order a prior `MSG_DELIVERY` claim store (`START_SMP_XFER`) that a bare `fence r,r` would not; `ipc-wait-pending-mp-weak.litmus` covers only the isolated bridge-bit MP, so the full fence stays until a model including the claim handoff proves a narrower form |
| WAIT_PENDING drain (`fastmsg.c` 1994) | waiter store buffer to remote spinner | the bridge-bit clear itself | drain the clear so a remote spinner stops seeing the stale value (progress) | `cpu_smp_mb()` after `ITF_CLR` | no; a liveness/progress fence retained by implementation policy, outside the stale-state MP proof |
| NVMe SQ doorbell (`nvme_doorbell_fence()`, `userland/dev-nvme/nvme.h:273`; called at `nvme-ctrl.c:220`) | driver to NVMe controller | submission-queue entry stores | SQE stores before the MMIO doorbell store | `fence w,o` | already narrow (device-store ordering, not a full fence) |
| NVMe CQ phase/CQE (`nvme_completion_fence()`, `userland/dev-nvme/nvme.h:285`; called at `nvme-ctrl.c:253`, `nvme-ist.c:122`) | NVMe controller to driver / IST | completion-queue entry fields | phase-bit read before the CQE-tail reads | `fence rw,rw` | no; the source records that `volatile` and `__atomic_thread_fence` are insufficient for the DMA-coherent CQE reads on RISC-V |
| VirtIO ring (`virtio_mb()` = `__sync_synchronize()`, `servers/lkl/virtio.c:127`; called at `virtio.c:420`, `servers/lkl/host.c` 934/1085/1101) | LKL guest and delegated VirtIO device | virtqueue descriptor / avail / used rings | descriptor and avail publish before the used observe, per the VirtIO spec | full barrier | no; matches the VirtIO spec `mb()` requirement |

The WAIT_PENDING publish/observe fences are the ones `ipc-wait-pending-mp.litmus`
proves load-bearing.  The driver-ring fences are device/DMA-ordering barriers
whose strength is set by the hardware interface (MMIO ordering, DMA coherence),
not a CPU-to-CPU handshake, so a CPU-only litmus does not model them; their
rationale lives at the cited source lines.

| Handshake | Writer stores | Publish point | Reader acquire point | Guaranteed lifetime |
| --- | --- | --- | --- | --- |
| Lock rank checking | lock class and instance on per-CPU held stack | local interrupt-disabled critical section in `kspinlock_lock()` | same CPU checks stack before recording nested acquire | only debug metadata; no object lifetime guarantee beyond the lock itself. |
| RCU grace period | writer unpublishes pointer, advances epoch | `rcu_sched_synchronize()` after unpublish | peer harts publish zero with release in `in_kcall_dec()` or publish a later quiescent state; waiters acquire-load zero | storage can be recycled only after every live peer hart has crossed one of those quiescent points. |
| Send queues to receive | sender queue links, `STATE_SEND`, `blocked_on`, bridge bit | `cpu_smp_mb()` before clearing the bridge bit / making waiter visible | receiver spins or locks until bridge bit is clear, then observes queue links | sender remains queued or ready-owned until reply/error path removes it. |
| Receive blocks waiting for send | receiver `STATE_RECEIVE`, channel receive queue links, bridge bit | queue insert under channel lock plus `cpu_smp_mb()` before bridge clear | sender observes bridge clear before matching receiver | receiver thread remains pinned by queue membership until send/reply state transition. |
| Reply wakes sender | reply data and sender state transition | data copy and state update before readying sender | sender returns through kernel exit after scheduler acquire | reply buffer lifetime is caller-owned; kernel only guarantees copied bytes and final status. |
| Notification delivery | notification payload, target queue link or pending bit | queue/pending update before readying target | target observes under channel lock or scheduler acquire | notification object stays queued until receive consumes it. |
| Kill or cancel of a blocking thread | requester: `RTMUX_FLG_THR_KILLSELF`, or `PTHREAD_CANCEL_PENDING` in the target's TLS plus `RTMUX_ITF_CANCEL_POSTED`; blocking hart: the wait state and `pc_curthread` | requester: `cpu_smp_mb()` after its stores, then it reads the target's state and active hart; blocking hart: `cpu_smp_mb()` in `block_recheck_arm()` after the displacement, then it reads the two flags | whichever side loads second sees the other's store: the requester calls `force_ready()` on a blocked target, or the blocking hart notes the thread in `pc_block_recheck` and `kernel_exit` delivers the request (`thread_block_recheck()`) before it dispatches anything | the noted thread is pinned (`tthread_pin`) from the note to the delivery; `force_ready()` claims the wait under the wait's own lock, so both sides acting is harmless; a cancel passes `_FORCE_CANCEL`, and only the wake that ends the wait, or marks the unblock of a reply wait for its server to end, posts `RTMUX_ATF_CANCEL`, before the thread can run, so a cancel whose wait another wake ended first leaves the thread alone. |

RTMux notification = the single async-delivery primitive unifying what Linux
splits across threaded-IRQ wakeups, eventfd, and completions. It is
value-carrying and queued, pulled by the receiver via MsgReceive; it is not a
POSIX signal and not a lossy badge.

## IPI Commands

IPI bits are defined in `kernel/include/smpswitch.h` and handled in
`arch/riscv/trap-handler.c`.

| Command | Receiver action | Ordering rule |
| --- | --- | --- |
| `IPI_RESCHED` | leave idle/WFI or return through scheduler path | Sender must publish runnable state before `SENDIPI()`. |
| `IPI_TIMESLICE` | scheduler tick handling | Same as reschedule. |
| `IPI_TLB_FLUSH` | `sfence.vma`, then completion-counter release | Sender must publish page-table changes before the IPI and wait for the counter when freeing/reusing storage. |
| `IPI_TLB_SAFE` | acknowledge safe TLB point | Used as a round trip; caller waits for bit clearance. |
| `IPI_CLOCK_LOAD` | reload local timer | Timer state must be visible before send. |
| `IPI_PARKIT` | permanently park receiver | Clears the online and scheduling masks before parking. |
| `IPI_CRASH` | enter crash rendezvous | The first crasher signals online CPUs and APs committed to join. The rendezvous includes CPUs already in crash handling and excludes parked CPUs. |
| `IPI_CONTEXT_SAVE`, `IPI_CHECK_INTR`, `IPI_INTR_MASK`, `IPI_INTR_UNMASK` | reserved or not-yet-implemented | New users must document the receiver side first. |

`send_ipi()` ORs the command into the target pending word and sends an SBI IPI.
If a caller depends on data written before the command, it must provide the
appropriate barrier before or through the atomic operation it uses.

An `IPI_RESCHED` taken in S-mode, inside a kernel call once a spinlock unlock
has turned interrupts on, only marks the thread (`RTMUX_ATF_SMP_RESCHED`; a
kill sets `RTMUX_FLG_THR_KILLSELF` before it sends). A tick taken there only
re-arms the timer, and on the boot hart leaves an overdue deadline to
`clock_catch_up`; it posts no `RTMUX_ATF_TIMESLICE`, which only a tick taken
outside a kernel call does. The return acts on the mark. Every
kernel call's return to U-mode looks, with interrupts off until the `sret`, at
what `kernel_exit` settles (`kexit_work_pending`: special-return flags, async
marks, a pending preemption, a departure, a boot-hart timer) and runs
`kernel_exit` if any is set, a call that fails or names no call included. A
`kernel_exit` pass
whose exchange of the async marks found work turns interrupts on to do it, and
ends with the same look, leaving out a timeslice mark alone and a due timer,
which the re-armed timer expires. A pass whose exchange found none still loops
on a special-return flag, since a fault marks its siblings for the kill before
it sends them the kill's IPIs, and on a pending preemption raised by an inline
wake that leaves no async mark. An interrupt taken after the look is taken in
U-mode and dispatched there.

| IPI | Writer stores | Release before trigger | Receiver acquire | Notes |
| --- | --- | --- | --- | --- |
| `IPI_RESCHED` / `IPI_TIMESLICE` | runqueue links, priority bitmap, preemption request | scheduler unlock or `fence w, w` before SBI send | scheduler lock acquire or `fence r, rw` at IPI entry | `__cpu_membarrier()` is load-bearing when no lock acquire pairs with the sender. |
| `IPI_TLB_FLUSH` | page-table entries and shootdown request | C11 release fence before send | IPI handler reads command after acquire, executes `sfence.vma`, then increments `pc_tlb_flush_done` with release ordering | Page-table storage must not be freed until all target CPUs acknowledge. |
| `IPI_TLB_SAFE` | safe-point request generation | release before send | acquire before publishing acknowledgement | Used as a rendezvous; caller waits for completion before recycle. |
| `IPI_CLOCK_LOAD` | per-CPU timer deadline | release before send | acquire before reading timer state | Redundant if timer state is protected by a lock acquired by both sides. |
| `IPI_CRASH` / `IPI_PARKIT` | crash reason and rendezvous state | `fence w, w` before send | `fence r, rw` at trap entry | No normal locks on receiver. |

PTE manipulation records `tlb_flush_pending` while the state machine is
serialized by `as_slock`, then releases that spinlock before waiting for
remote acknowledgements.  Roottask hands `ksys_manipulate` at most one 2 MiB
region per call (`PTE_OP_PREEMPT`, `EINVAL` otherwise), and the page tables a
call creates are taken from the allocator before `as_slock` and only installed
under it (`PTE_RESERVE_MAX`), so one hold covers a bounded walk.  The flush
helper performs the local `sfence.vma`, sends `IPI_TLB_FLUSH` to the target
harts, and waits until each target's `pc_tlb_flush_done` counter advances.
Outside a spawn's load, a MAP that only filled empty slots needs no remote
flush (the local fence covers it); any other change of a user address space
flushes the harts whose satp holds it or is about to (`cpu_tlb_flush_adp`,
reading the `pc_as_adp` and `pc_as_adp_next` that `as_switch` stores around
its fence and satp write), since a hart in another address space dropped every
translation of it at its last switch.  Kernel tables and a load's changes that
cannot wait for its start still flush every hart (`cpu_tlb_flush_complete`).
The receiver increments that counter only after its own `sfence.vma`, so
callers may free or recycle page-table storage, or a page they unmapped, only
after the helper returns.

The kernel therefore treats a user address it has checked as one that can go
at any time.  Interrupts are on wherever a call holds no spinlock, so an unmap
on another hart can finish between two of the call's locks, and a translation
the hart does not hold needs no flush to be gone.  A sync call checks its words
once (`sync_probe`) and uses them again under its chain locks, so each of those
accesses goes through `kernel/include/sync-word.h`: a page fault on one is
skipped by the trap handler.  A load or an atomic then reads a word that is gone,
and a call that can still be undone fails with `EFAULT`.  A store is dropped and
reported nowhere: the call had done its work, and the word it was for no longer
exists.  Two states outlast the page.  A thread already queued waits on, as it
would had the page gone a moment later, and a mutex handed to a condvar waiter
before its page went stays that thread's, though its wait reports `EFAULT`.
The kernel cannot release it for the thread: that takes a write through a mapping
the thread no longer has, to a page that may by now be something else. It is a
thread that unmapped a mutex it holds, and like one it blocks the others while it
lives: once it has exited, a lock through any other mapping gets `EOWNERDEAD`
(robust) or `ENOTRECOVERABLE`. A locker finds that out from the owner in the
word, since the owner's exit had no mapping to mark it through (suite
`sync-gone`). A waiter queued before that exit is told by the exit itself,
through the waiter's own mapping, which works only for a word on one page: one
queued on a word across two pages waits on. An unlock that fails with `EFAULT`
because the owner word is gone leaves the thread the owner, and it can still
release the mutex through another mapping. `--sync-unmap-window` (mode
`debug-inject`) unmaps the word of each call in that gap, `--sync-two-page` one
page of a word that lies across two, and `sync calls on a word unmapped
meanwhile` (suite `user-ptr-negative`) races them with no injection.

A wait for those acknowledgements reports a late hart and goes on waiting.
`cpu_tlb_flush_complete`, `cpu_tlb_flush_as` and `cpu_tlb_flush_adp` report a
target hart that has not answered in `TLB_ACK_REPORT_MS` (250 ms,
`arch/riscv/cpu-pte.c`), once per shootdown, naming the hart, the wrapper, its
caller's return address and the time waited, after reading the hart's ticket
once more; when such a wait ends they name the last hart to answer, how long
it took, and whether it went offline instead.  They never give up on a hart.
Waiting is safe: nothing the old entries name is reused before the
acknowledgement, so a slow hart costs time, not memory safety.  And a
wall-clock limit inside a guest cannot tell a dead hart from one its host has
not run, or from the guest paused as a whole.  A hart that really is dead, or
spins with interrupts off for good, is named by the hart watchdog on a
`CONFIG_STALL_DETECTOR` kernel (`kernel/debug/hartwatch.c`), which logs a hart
whose timer interrupts have stopped for 2 s; the waiter keeps taking its own
interrupts, so it keeps watching.  The wait re-sends the IPI every 1024 spins
and ends early for a hart that goes offline.  Page refresh
(`cpu_tlb_flush_adp_by`, `KREFRESH_WAIT_US`) keeps its own deadline and does not
report: on a late hart it takes back no page and the call fails with `EAGAIN`.

Neither line waits for the console lock: each is written only if the lock is
free at once (`kprintf_bounded`), else parked, and a parked report is written
at the first later look of the wait (every 64 reads of the ticket) that finds
the lock free (`kprintf_flush_parked`).  The waiter may be asked for another
shootdown at any time and must not spin behind another hart's print.  A hart
stuck while it holds the console lock therefore still hides the report for as
long as it holds it.  The 250 ms is sized for QEMU TCG on a loaded host:
four-hart `rt-check-instr` runs there saw legitimate acknowledgements take up
to 42.1 ms (`docs/rt-budgets.md`, TLB shootdown waits).  A false report costs
one line.

A kernel path that keeps interrupts off for long delays every shootdown of its
hart unless it answers the flush requests made of that hart as it goes
(`cpu_tlb_flush_poll`).  Page refresh's waits, the SMP bring-up waits for a
hart to join (up to 500 ms each) and `__KSYS_DBGPRINT`, which any process can
call with any length and which writes to the SBI console 256 bytes at a time,
do.  A kernel call runs with interrupts off from entry to its return or its
next restart, so the same holds for a call that user input can make long; the
transfer paths end each step on a time budget (`XFER_BUDGET_US`) and restart.

`inject tlb-held HART MS` (`INJECT_OP_TLB_FLUSH_HELD`, `CONFIG_DEBUG_INJECT`)
holds a hart with interrupts off and shoots down across the hold, failing
unless the ticket that call posted the hart was posted inside the hold,
answered, and the call returned after the hold ended.  The `debug-inject`
suite checks a 125 ms hold is waited out.  The `tlb-shootdown-late` QEMU mode
runs a 64 KiB `dbgprint` on one hart while another unmaps pages of the same
process, and requires the count of flush requests `ksys_dbgprint` answered
between its chunks (`INJECT_OP_DBGPRINT_POLLS`) to rise during the print; then
it requires a 125 ms hold not to be reported (tried again if the host stretched
the wait past the limit) and a 1 s hold to be reported, naming the hart, no
sooner than 250 ms and within 400 ms after, and waited out.  The held hart is
hart 1, not the highest, and the line on how the wait ended must name it, not a
later hart found already answered.

`mm_mdestroy` takes a process's page directory out of its `address_t` under
`as_slock` before `cpu_pgdir_free` frees it: a manipulation of that address
space already in `cpu_pte_manipulate` holds `as_slock` across its walk and
finishes first, and one that starts later finds no directory and fails with
`ESRCH` (the debug-inject PTE probe reads the directory under the same
lock). That covers only the window before `mm_mdestroy` frees the
`address_t` itself: roottask must not pass an `adp` to the kernel once
`process_shutdown` has returned. Process exit keeps to that by unmapping the
whole range and finalizing the map (`as_mdestroy_pid`) under the process's
address-space write lock before `process_shutdown`, so a later fault or map
request finds no entry to map, while mappings reached through a shared object
(`or->adp`) are taken off the object's reference list by that unmap
(`memref_del`) under the object lock that those walks hold. Exit does not
check the unmap's result: `as_mdestroy_pid` unmaps whatever entry still
references an object, special entries included (`UNMAP_KEEPNONE`), and warns
"still maps an object after its unmap", so no reference names the address
space once it is shut down; the debug-inject `--exit-unmap-failure` stage skips
the exit's unmap and checks that the object's pages come back. Only an entry
that survives even that keeps the map (warning "an object is still mapped"),
and its reference's `adp` is then left dangling for the next walk of the
object.

The current regression suite includes a stale-map check: after `munmap()`, a
spawned helper touches the old address and must die with `SIGSEGV`.  QEMU CI is
currently single-hart, so the implementation contract is covered by code review
and build/runtime smoke; a measured multi-hart latency provenance block is still
required before making a hard realtime release claim.

## Trap Context

Trap and hard-IRQ paths may acknowledge, mask, record a claim, set pending
state, send an IPI, and ready an already-known waiter through the established
kernel path.  They must not allocate, block, call libc, perform
scheduling/IPC state transitions that can sleep, or perform unbounded queue
walks.

| Entry point | Allowed | Forbidden |
| --- | --- | --- |
| External interrupt trap | claim/mask, record `interrupt_t` fire, wake attached IST/event | allocation, device queue draining, IPC send/reply work, unbounded demux loops |
| Timer interrupt | bounded timer expiry accounting, ready already-known timeout waiters | arbitrary callbacks or I/O-service policy |
| IPI trap | consume command bits and run the command-specific bounded action | normal message-path blocking or allocator paths |
| Fault/ecall trap | enter normal kcall/fault machinery after context save | treating hard-IRQ restrictions as relaxed before leaving trap context |

Device-specific draining belongs to the user-mode IST.  See
`docs/irq-contract.md`.

## Management IPC Lock State

No synchronous management IPC while holding roottask object locks.  The current
§7 management graph is still collapsed into roottask, but the target graph is
`coresrv -> namesrv`: process/memory lifecycle may ask namespace questions, and
namespace code must not call back into process/memory while holding namespace
state.

Current rule: snapshot inputs under `path_mutex`, drop the lock with
`path_node_complete()` or `pthread_mutex_unlock(&path_mutex)`, then call
any blocking IPC/open path and revalidate with generation or
`namespace_version` before binding the result.  The host
`test-management-ipc-lock.py` check rejects obvious new `msg_send*`, `open`,
`sopen`, `_connect`, or `name_open` calls while `path_mutex` is held.

## Sender Identity and Process Snapshots

Sender identity is kernel-derived, never taken from message payload.
`msg_receive()` reports the sending process from the receive-time `connect_t`
(`cop->process->pid`), so a client cannot forge a peer pid by embedding one in
the message body.  Endpoint authority follows the same rule: a `MsgSend*` is
authorized by the generation-tagged endpoint cap behind the descriptor, not by
any caller-supplied identifier.  An operation forwarded to the remote IPC
service for a virtual thread (a read, write, reply, error, event delivery or
channel destroy) is the exception to the connection rule: it travels on the
service's own connection, while the thread that sends it is the local server's.
Its `_msg_info.pid` and `_msg_info.tid` both name that thread.

Cross-CPU process snapshots (`kext_proc_query`, the `fault_siginfo` exit
status) are lockless advisory reads post-BKL.  A field mutated by the target on
another CPU — `fault_siginfo` while that process takes a fatal fault,
`num_active_threads` during teardown — may be observed torn.  This is
acceptable because every snapshot field is plain data with no embedded pointer
the reader dereferences, so a torn value is at worst stale, never unsafe.  Do
not add a lock for a single field here; the whole snapshot shares the
advisory-read contract.

## Scheduler

`kdispatch_t` is per-CPU runqueue state.  Type and API names follow POSIX and
Linux-kernel convention (snake_case, `_t` suffix).  Scheduler code mutates
dispatch lists under the target dispatch lock.  Cross-CPU steals and
remote wakeups must lock the target dispatch and use a stable ordering when
more than one dispatch lock is needed.

`thp->dpp` names the queue a READY thread is on, but a wakeup that queues the
thread for another hart, and a steal, change it under the lock of one queue only.
A hart that reads `dpp` without a dispatch lock therefore reads it again, with
the state, once it has the lock (`thread_lock_dispatch`, used by a priority
change).  The wakeup stores `dpp` before it publishes READY
(`thread_publish_ready`), and the steal publishes RUNNING before the new `dpp`
(`thread_publish_stolen`), so READY with an unchanged `dpp` means the thread is
linked on the queue locked.  A priority change that took the thread off its old
queue in that window wrote through NULL links.  The case `priority change while a
wakeup moves the thread` of `tests/userland/sync.c` holds both sides there.
Every path that acts on a READY thread it does not itself hold takes the queue
this way: a priority change, a move within a level (`SchedSet` ADJTOHEAD and
ADJTOTAIL, and the head move after a lowering SETPRIO,
`dispatch_move_in_level`), and `unready()` of a thread that is not running
(a stop, a teardown).  `idle_pick_thread` takes threads only off queues; there
is no scan for a READY thread on none.

A thread that `select_thread` took off a queue (its own hart's, or stolen) and
that the caller will not run is put back (`dispatch_requeue_head`): lowering
the running thread in `adjust_priority` takes the best thread at the new
priority, and the one it took may rank below that (the local scan goes by the
list a thread is on, not its priority).  A priority change cannot land in the
steal's window: every one runs under `sync_pi_slock`, which the lowering holds
across `select_thread`.

A wakeup reads the priority it queues the thread at only after it has stored
READY (`ready_queue_prio`, a full fence between).  A priority change that finds
the thread waiting stores the priority, fences, and looks at the state and
`dpp` again (`reprio_missed_wake`); if either moved it goes round, under the
lock of the queue the thread is on now.  One of the two loads sees the other's
store, so the thread is never left on the list of a priority it no longer has.
The cases `move within a level of a thread a steal takes`, `stop while a wakeup
moves the thread` and `priority raise while the thread is being readied` hold
each window.

| RTMux state/policy | Linux-familiar analogue | Notes |
| --- | --- | --- |
| `STATE_RUNNING`, `STATE_READY` | `TASK_RUNNING` | Ready and currently running share Linux's runnable analogue. |
| `STATE_RECEIVE`, `STATE_REPLY`, `STATE_SEND`, `STATE_INTR` | blocking wait states | Exact wake source is RTMux IPC/interrupt state, not Linux wait queues. |
| `STATE_NANOSLEEP` | timed interruptible sleep analogue | Timeout path must preserve bridge-bit and scheduler ordering. |
| `SCHED_FIFO`, `SCHED_RR`, `SCHED_OTHER`, `SCHED_SPORADIC` | POSIX scheduler policies | Names are already POSIX; RTMux policy enums stay unchanged. |
| `pc_curthread` (current thread) | `rq->curr`, `p->on_cpu` | A thread is current on at most one hart. Only the owning hart writes its slot, through `set_active_thread`. A thread becomes current from `STATE_READY` only by being unlinked from a dispatch queue under that queue's `LOCK_CLASS_SCHED` lock, or from a wait state when its waker hands it the waker's own hart (`block_and_ready`). A hart that queues its current thread READY (`resched`, `yield`, `adjust_priority`) switches away from it before it drops that lock. A wait has one waker: it claims the wait under the wait's own lock (a receiver: by unlinking it from the channel's receive queue under `chp->lock`; `force_ready` leaves an unlinked receiver to the claimer) and readies the thread once. `ready()` first waits until the thread's hart has switched away from it, and ignores a thread that is current and runnable; a past-deadline timeout armed by `block()` is delivered after the switch. `CONFIG_DEBUG_DISPATCH_OWNER` crashes on a second claim of a current thread or on queueing one. |

### Scheduling claim

Two scheduling changes of one thread do not overlap: `sched_thread` holds the
thread's `sched_setting` claim, so a change cannot free or overwrite (as a
round-robin time slice over the union) the sporadic data another one is
installing or writing, and `thread_destroy` closes it for good
(`sched_set_final`) before its sporadic cleanup, on every path a thread dies by
(a thread that process exit stamped dead included) and before it clears the
schedinfo union, so a later change (from a caller that pinned the thread) fails
with `ESRCH` instead of giving the dying thread sporadic data again; the pass
that closes the claim owns the cleanup.

A change can wait a grace period while it holds the claim, so a second one waits
with interrupts on and reports a quiescent state (`rcu_sched_quiescent`) on each
turn of its wait, which keeps the first one's grace period from waiting for it;
an interrupt it takes ends before its next report.  A waiting change looks at
its hart after every failed take, on each turn of its wait and once more when it
has taken the claim after a wait: as soon as the hart has a thread to switch to
(`NEED_PREEMPT`, a reschedule or timeslice flag) it reports a quiescent state,
hands back a claim it took and gives the hart up with nothing changed yet, so a
thread woken there does not wait out the holder's grace period.  A `SchedSet`
restarts the call from its entry; the creation's special return
(`thread_specret`, an explicit policy) leaves its work pending
(`args.wa.sched_pending`, `RTMUX_ITF_SPECRET_YIELD`), `kernel_exit` takes the
posted reschedule before it runs the special return again, and that goes on at
the policy.

`thread_destroy` cannot give way: past its point of no return the thread is dead
and nothing calls the destroy again.  One atomic step sets `SCHED_SET_CLOSED`,
which refuses every later take with `ESRCH`, so only a holder of that moment can
be left, and the destroy waits for it no longer than `SCHED_SET_CLOSE_WAIT_NS`
(1 ms, the reap's own grace-period budget), and not past a preemption or a
reschedule posted on the destroying hart: the holder's change may
wait a grace period, during which the destroying hart would run nothing else.  A holder still
there is handed the rest (`SCHED_SET_HANDED`; of the hand-over and the holder's
release, the one that comes second sees the other, so exactly one of them cleans
up): its release does the sporadic cleanup and clears the schedinfo while it
still pins the thread, and the destroy goes on without them and leaves the free
to `thread_reap_poll`, which waits for that pin.  Two reaps still wait for the
pin in place: the instrumented reap, which waits out its whole grace period for
its statistics, and one with timers disabled (`kopt.disable_timer`), where no
later poll may come.  The handed cleanup waits a grace period of its own, which
needs the destroying hart too, so that wait (`tthread_wait_unpinned`) takes
interrupts and reports `rcu_sched_quiescent` each pass, as `sched_set_final`
does; it lasts the rest of that one change, its grace period included.

## Turnstile Prerequisite

The sync chain is FreeBSD umtx-style: hashed wait queues keyed by the user
`sync_t *`, with per-key priority-ordered wakes.  FIFO order is preserved
across equal-priority waiters on the same key; unrelated keys colliding on
the same physical chain remain isolated.  `sync_dequeue_head()` scans the
chain for the matching key and returns the highest-priority waiter
explicitly, so the wake decision does not depend on insertion order being
maintained by `sync_enqueue()`.

Priority-inheritance and priority-ceiling work layers turnstile state on top
of this chain.  Owner tracking, boost propagation, deboost, and the
ceiling-enforcement gate are specified in `docs/pi-pc-design.md`; any field
that survives a turnstile change must obey this RCU and lock-order contract
before the kernel advertises realtime POSIX mutex protocol compliance.

## IPC capability-use window (Spectre-V1 stance)

Scope honesty first: the authority path on the IPC send fast path is NOT
branchless, and nothing here claims it is.  The shared validator
cap_lookup_pin_typed (kernel/cap/table.c), reached by
rtmux_cap_lookup_pin_context, compares index against table->nslots and then
loads table->slots[index]; that magnitude compare is a textbook
Spectre-V1 bounds-check-bypass surface.  RTMux leaves it unmitigated on purpose.
Per the TODO "Open Questions" Spectre stance, no speculation barrier, no index
mask, and no speculative-load hardening are added here: this is a named gap, not
a silent one, and it will only be revisited behind a measured threat that
justifies the fast-path round-trip cost.

What the section 14 gate does enforce is a regression bound, not a proof.
scripts/check-cap-v1-branches.py disassembles the built kernel objects and
freezes the ordered conditional-branch signature of each audited window, so a
fast-path edit that adds a NEW data-dependent branch to those windows (a second
bounds check, a signedness test, or a secret-dependent branch inserted between
capability validation and the slot->object load), or that reorders the existing
branches, changes the signature and is caught.  The signature is ordered rather
than a bare count so a swap that leaves the count unchanged still fails.
`make check-cap-v1` runs it after a build; a planted bounds-check branch changes
the signature and fails the gate.  The gate is calibrated to the make defconfig
build with the in-tree riscv-none-elf toolchain; a deliberate toolchain or
config change that alters codegen is a review event, not an automatic pass.

Coverage boundary, stated plainly: the gate freezes the two standalone callee
bodies, the shared authority validator and the object lookup, because those are
where every mistrainable magnitude (bounds) compare on the send authority path
lives.  The caller-side glue in connect_lookup_in (kernel/include/core/globals.h) is
static inline with no standalone symbol, so its branches (the generation
discriminator that picks the cap path over the legacy coid path, the
side-channel-vs-fd vector select, and the cop != object recheck after the
lookup) are inlined into ksys_msg_sendv and are not independently frozen here.
That glue adds only equality and select branches, no magnitude compare, so it
carries no Spectre-V1 bounds-check-bypass surface today.  A future edit that
introduced a bounds compare into that inline glue would not be caught by this
gate; freezing it would mean auditing the whole ksys_msg_sendv body, whose
unrelated churn would make the gate noisy.  That trade is deliberate: the gate
covers the mistrainable primitives, not the full inlined send path.

Audited windows and their frozen branch classification:

| Window | Branch | Role | V1 disposition |
| --- | --- | --- | --- |
| cap_lookup_pin_typed | 3 zero tests (table, slots, object non-NULL) | argument sanity | non-secret, no slot access reached yet |
| cap_lookup_pin_typed | index == 0, index >= nslots (1 bgeu) | slot bounds | the one accepted V1 bounds compare per this window |
| cap_lookup_pin_typed | 1 lock spin test (ticket owner != ticket) | cap_lock acquire | control flow on the lock word, no authority datum |
| cap_lookup_pin_typed | rights == 0 | reject empty-rights lookup | authority check, precedes use |
| cap_lookup_pin_typed | state == LIVE, generation match, object type, rights subset | authority validation | must precede the slot->object load; no branch sits between the last of these and the load |
| cap_lookup_pin_typed | pin_count == UINT32_MAX | refcount saturation | liveness, not authority; still precedes the object publication |
| vector_lookup2 | id >= nentries (1 bgeu) | vector bounds | the accepted V1 bounds compare on the post-cap object lookup |
| vector_lookup2 | slot-empty test, tag test | membership | non-secret vector metadata |

The invariant the gate protects, within the two audited callee bodies: the only
bounds compares in these windows are the two recorded above, and the authority
checks (state, generation, rights) remain the last data-dependent branches
before the validated object is read.  A new or reordered branch in either window
is a gate failure that a reviewer must justify here before regenerating the
golden with the script's --emit mode.

The six-hart early-crash regression requires four participants. CPUs 3 and 4
crash after committing to join, CPU 2 parks, and CPU 5 never joins. Three
successive boots reported the exact count. In three alternating four-hart
rt-check pairs with single-threaded TCG and an instruction clock (shift 1),
scheduler p99 was 41.6, 4654.2 and 19.0 microseconds on the baseline and
19.0, 16.2 and 41.6 microseconds with the direct running-CPU lookup. All six
checks passed. Parallel TCG on the loaded host showed millisecond-scale
variation on both revisions. These measurements establish no hardware
worst-case bound.
