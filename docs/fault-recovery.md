# RTMux Fault Event And Recovery Model

This note defines the current structured fault-event contract. It is a runtime
contract, not a promise that every recovery policy is complete. Rows marked
`specified` define the required behavior and name the current implementation or
evidence boundary; rows marked `tested` have an executable gate.

## Event Record

Every recoverable fault decision has these fields:

| field | meaning |
| --- | --- |
| event_id | Stable event class from the taxonomy below. |
| severity | `deny`, `thread-fatal`, `service-fatal`, or `system-fatal`. |
| subject | Process, thread, endpoint, service path, or kernel subsystem deciding the event. |
| cause | Trap cause, errno, denied capability, watchdog name, or crashed service generation. |
| action | Kernel or supervisor action before the subject can run again. |
| authority_delta | Must be `none`; recovery must not grant new authority. |
| evidence | Test, proof, or design row that currently backs the contract. |

## Recovery Rules

- The kernel fault path may mark a thread/process dead, return an errno, or
  force-ready waiters, but it must not allocate dynamically to decide the fault.
- A user thread that takes an unrecoverable CPU exception is reported through
  wait status before the parent can reap it.
- A process whose last thread is gone is ended by one kernel notification. Were
  it lost, roottask's heartbeat finds the process and sends the notice again: a
  pass every five seconds asks about at most 256 processes, and one found with no
  thread and no cleanup on two passes running is taken as lost. With up to 256
  processes that takes 5 to 10 seconds, and 5 more for each further 256.
- Capability denial returns an errno and leaves object authority unchanged.
- Service restart is user-mode policy. A replacement service must reacquire its
  resources and publish a fresh generation; stale handles must fail closed.
- Watchdogs may stop or fail a probe, but a watchdog expiry is not yet a general
  kernel recovery event.
- Robust mutexes follow POSIX.1-2024: when the owning thread or process dies,
  the next waiter or locker gets `EOWNERDEAD` with the mutex held,
  `pthread_mutex_consistent` repairs it, and an unlock without the repair makes
  it `ENOTRECOVERABLE`. A non-robust mutex whose owner dies is left
  `ENOTRECOVERABLE` too: its blocked waiters, and every blocking lock that
  finds the dead owner, fail with that errno instead of hanging. The kernel
  keeps no record of such a hold, so a mutex nobody was waiting on when its
  owner died is detected by the next locker that has to wait; a `trylock`
  reports `EBUSY` until then. Limits: an owner that dies between the user-space
  release and the kernel hand-off, and an owner id reused by a live thread, are
  not detected. A thread holds at most `ROBUST_HELD_MAX` (64) robust mutexes at
  once (`robust_rec_get` in `kernel/sync/wait.c`): a lock of one more fails
  with `EAGAIN`, as does a robust lock when the kernel cannot allocate the
  holder record.

## Taxonomy

| event id | severity | trigger | kernel action | supervisor notification | recovery option | immutable log fields | allocation rule | authority delta | evidence | status |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| illegal-syscall | deny | Unsupported private operation from an unprivileged process, or a system call number past the table. | Return capability-masked `EPERM` for a private operation and `ENOSYS` for an out-of-range number; no object mutation; the console report is rate-limited per call site. | None. | Caller handles errno. | slot, pid, tid, errno. | No dynamic allocation. | none | `scripts/qemu-regress.sh` mode `fault-recovery` checks an unsupported private call from an unprivileged process, and 10^5 out-of-range calls against the report bound. | tested |
| invalid-capability | deny | Malformed, stale, or unauthorized capability handle. | Reject the operation with `EBADF` or `EPERM`; do not resolve an object pointer. | None. | Caller handles errno; held caps unchanged. | cap type if decoded, pid, tid, errno. | No dynamic allocation. | none | `scripts/qemu-regress.sh` mode `fault-recovery`; `tests/userland/capgate.c`; `make check-cap-namespace`. | tested |
| user-page-fault | thread-fatal | User instruction/load/store page fault outside a recoverable copy window. | Stop the faulting thread/process and report `SIGSEGV` through wait status; the console report is rate-limited per call site. | Parent observes wait status. | Parent reaps or restarts the process. | pid, tid, signal, fault address, pc. | No dynamic allocation in the trap decision. | none | `scripts/qemu-regress.sh` mode `fault-recovery`; `tests/userland/main.c` fault fixtures; `tests/userland/stack-guard.c` main- and worker-stack overflow onto the guard page. | tested |
| watchdog-expiry | service-fatal | A bounded probe's watchdog observes no forward progress before its deadline. | The probe fails closed; general kernel restart policy is not implemented. | Probe log names the stalled phase. | Supervisor or test runner restarts the workload. | watchdog name, phase, deadline, pid/tid if known. | Watchdog decision uses preallocated probe state. | none | `tests/userland/rt-latency/preempt-latency.c`; `docs/rt-budgets.md`. | specified |
| owner-death | deny | A thread/process exits while owning a sync object or service generation. | Hand a robust mutex to its highest-priority waiter with `EOWNERDEAD`, or mark it dead so the next locker gets `EOWNERDEAD`; a non-robust mutex is left unrecoverable and its waiters fail with `ENOTRECOVERABLE`; stale service handles fail closed. | Waiter errno or service health-path disappearance. | Waiter handles `EOWNERDEAD`/errno; supervisor may restart service. | owner pid/tid, object address or service path, errno. | Sync teardown uses existing wait queues; no allocation in the wake decision. | none | `scripts/qemu-regress.sh` mode `syscall-testing` runs the robust- and non-robust-mutex thread- and process-death tests in `tests/userland/sync.c`; `kernel/sync/wait.c`; `tests/userland/rt-latency/logger-restart.c`. | tested |
| debugger-death | deny | The owner of a `/proc/<pid>/as` write descriptor (a debugger) or its target exits while the debugger is attached. | Owner first: roottask closes the descriptor and detaches (`kext_debug_detach`, `kernel/ext/debug.c`). The debugger object is taken off the process, and an attach is refused with `EBUSY` until the detach call returns (a direct attach by a holder of the debug capability included), or, when the detach leaves a kill to its caller, until the target is gone; the detach pins the target outside the limit other pins keep, so it never gives a stop up for want of a pin (`process_pin_reserved`, `kernel/ext/process.c`), a target it stopped is killed by roottask as by `SIGKILL` when the debugger asked for `_DEBUG_FLAG_KLC` without `_DEBUG_FLAG_RLC`, and otherwise runs again: also when it asked for neither, as no debugger owns the stop once it is gone and a later one could not resume it (the detach clears the debug-stopped flag a debugger run needs); a thread the debugger froze is thawed with it, as is one a debugger run left frozen while the rest of the process ran; threads still held while a run steps the current thread over a breakpoint are continued too. A thaw while the process runs continues the thread, and does not take off a process stop that lands during it (the continue looks at the process under the stop lock). A freeze or thaw needs an attached debugger (`EINVAL` otherwise), so no freeze lands after the detach's thaw. A continue (a detach, a debugger run, `SIGCONT`) that lands while a target thread is on its way into the stop is not lost: the thread looks at its pending stop again under `thread_stop_slock` and keeps the lock until it is off its hart, and the continue readies it under the same lock (`thread_stop_self`, `thread_stop_clear`, `kernel/sched/dispatch.c`). A ready path that parks a thread with a pending stop takes no stop lock; the continue waits until that path has stored its decision (`thread_stop_park`, `thread_stop_park_wait`). The object and its breakpoints are freed after an RCU-sched grace period, so a debug call or target fault still in the kernel never sees them freed. Target first: process destroy frees the attached object once the process has no threads and no pins (`kext_process_destroy`, `kernel/ext/process.c`), a debugger blocked in `DEVCTL_PROC_WAITSTOP` is answered with `ESRCH` (`procfs_target_gone`), and the descriptor left open fails on the dead pid and closes without effect. A detach from a terminating target leaves its reap to the last-thread notification, so the parent still gets the wait status. | Parent observes the target's wait status. | The debugger reattaches or handles errno. | pid. | Frees only.  | none | `tests/userland/debug-lifetime.c` (suite `debug-lifetime` of `scripts/qemu-regress.sh` mode `syscall-testing`): target exit and kill while attached, debugger death with the target running and stopped, a waiting debugger, a detach from a stopped zombie, kill-on-last-close, a second debugger refused with `EBUSY` while the first keeps the target stopped, a detach with neither close flag, a freeze and a thaw through a write descriptor on the process itself (which attaches no debugger) refused with `EINVAL`, a detach from a job-control stopped target, a thaw after a debugger run, a detach during a step over a breakpoint, and a thaw and detach on a thread held by its own `RTMUX_TCTL_ONE_THREAD_HOLD`. The detach from a stopped zombie also frees a breakpoint after the target's address space is gone. The `debug-inject` stage `--debug-edges` covers the refusal of an attach before a kill-on-last-close kill lands, detaches of a target with every ordinary pin taken, and a process stop during a thaw's continue. The `debug-inject` stage `--debug-attach-flags` (`tests/userland/capgate.c`) refuses a `/proc/<pid>/as` write open beside a debugger attached without procfs, and that debugger stays attached. `--stop-continue-window` (mode `debug-inject`) holds a thread after it decided to stop and before it published the stop (`INJECT_OP_STALL_STOP`) and continues it there by `SIGCONT` and by a debugger run; the thread must run on once the hold ends. An attempt whose continue is held up until the hold ends (something on its path waited for the held hart) shows nothing and is tried again, up to three attempts; a thread left stopped fails at once. The same stage holds a ready path before and after it stores the stop and continues the thread there, for a send and for a pulse; the thread must run, and be made ready once. | tested |
| kernel-fault | system-fatal | A CPU exception taken in S-mode, or a failed kernel check (`crash()`, `CRASHCHECK`). | The one path for a fatal kernel fault: `strap_handler_c` (`arch/riscv/trap-handler.c`) writes the trap report (cause, pc, faulting address, page walk, registers) into the hart's crash buffer, or `crash_halt` writes the check's message there; entering crash mode sends the other harts a crash IPI, which has each one write where it was and its current thread into its own buffer, and the hart then joins `crash_rendezvous` (`kernel/printk/kprintf.c`). The rendezvous waits a bounded time for the others to arrive, prints every non-empty buffer between `=== CRASH DUMP ===` and `=== END CRASH DUMP ===` with the count of harts that arrived out of those expected, and halts. A hart that never takes the IPI is neither stopped nor reported. No kernel debugger hook and no reboot: the harts that arrived stay halted for a debugger or the harness's gdb dump. | Console crash dump. | Restart the machine. | Trap: scause, sepc, stval, hart, active pid/tid, registers. Failed check: hart, the check's message, the tracelogger ring. Each hart the IPI quiesced: sepc at the IPI, current pid/tid. Harts arrived and expected. | Per-hart crash buffers are static; the dump does not allocate. | none | `scripts/qemu-regress.sh` mode `crash-inject` (`--gdb-on-timeout`) crashes a hart through the same path and requires the console dump and a complete gdb state dump of every hart; a hart that misses the crash IPI, which the rendezvous tolerates, has no gate of its own; `crash-inject-shutdown` covers the other way a crash ends, the SBI power-off of a roottask crash (`root_crash`). | tested |
| server-crash | service-fatal | User-mode service exits or faults after publishing a path. | Kernel/roottask reclaim process-owned endpoints, connections, caps, and resource claims. | Health path disappears or old handle returns `EBADF`/documented errno. | User-mode supervisor starts a new generation that reacquires resources. | service path, old pid, new pid, stale-handle errno. | Restart policy runs in user mode; kernel reclamation uses existing teardown state. | none | `scripts/qemu-regress.sh` mode `logger-restart`; `tests/userland/rt-latency/logger-restart.c`; `docs/service-frontend-abi.md`; mode `rt-abuse` (`make check-rt-abuse`): a server denied an authority it was never granted, then faulting under load, reaped and restarted by its user-mode supervisor, its old connection failing `EBADF`, while a SCHED_FIFO periodic task misses no deadline (`tests/userland/rt-abuse.c`, `scripts/rt-abuse-check.py`). | tested |

## Claim Limits

The fault taxonomy is the required event vocabulary for new recovery work. It
does not claim whole-system availability, automatic respawn, or a
kernel-managed service supervisor. Any new row must
name the authority delta, allocation rule, and executable evidence before its
status can be `tested`.
