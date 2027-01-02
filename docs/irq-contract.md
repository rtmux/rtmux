# RTMux IRQ Contract

RTMux handles device interrupts through user-mode Interrupt Service Threads
(ISTs).  Linux developers can think "threaded IRQ handler" for orientation, but
RTMux ISTs are ordinary user-mode threads attached with `interrupt_attach_thread()`.

## Hard-IRQ Path

The kernel trap path may:

- claim the interrupt from the controller;
- mask the source when the controller requires it;
- record pending state;
- wake the attached IST or deliver the attached event.

The PLIC dispatch records the claim and masks the level before it wakes or
delivers anything. A woken receiver that is not pinned to the claiming hart (an
`__interrupt_attach_event()` channel receiver) can run on another hart at once
and call `__interrupt_unmask()`; that unmask must find the mask to drop and the
claim to complete. Masking after delivery let such an unmask land first, as a
no-op, so the late mask then held the level masked through the next fire.

The PLIC unmask completes that deferred claim, on the context of the hart that
took it, before it routes the source to its owner hart (rewriting the per-hart
enable bits) and before it raises the source priority. The PLIC specification
has a target silently ignore a completion for a source not enabled on it, so
completing after a re-pin had cleared the claiming hart's enable bit would leave
the source in service for good. The completion also sets the claiming hart's
enable bit first, while the source priority is still 0: a hart records its claim
only once it holds the interrupt lock, so a detach and re-attach pinned
elsewhere can clear that bit before the claim is recorded. QEMU accepts a
completion either way, so the guest lanes cannot show this ordering; it rests on
the specification.

The hard-IRQ path must not allocate memory, call libc, block, call `msg_send()`,
drain device queues, or run arbitrary driver policy.

## IST Path

The IST owns device-level work:

- call `interrupt_wait()` in a loop;
- drain the device completion source at thread level;
- notify other driver threads with notifications, mutexes, condition variables, or
  file/device APIs as needed;
- call `__interrupt_unmask()` only after the device is drained far enough that the
  same interrupt will not immediately refire forever.

Because the interrupt remains masked until `__interrupt_unmask()`, an IST must not
sleep for an unbounded time before unmasking.  The latency budget belongs in
`docs/rt-budgets.md`.

## Attach / Unmask Checklist

Every `interrupt_attach_thread()` user must satisfy this order:

1. Initialize the shared state the IST or control thread will touch.
2. Program or clear the device source so stale status is not left pending.
3. Attach the IST.
4. Drain or acknowledge any source state that can already be visible.
5. Unmask only after the source can be handled by initialized state.
6. After every `interrupt_wait()`, drain or acknowledge before unmasking again.

Audited drivers:

| Driver | State initialized before source can fire | First unmask rule | Shared queue rule |
| --- | --- | --- | --- |
| `userland/dev-nvme/nvme-ist.c` | Admin/I/O CQ rings, per-queue gates, controller vector, and IST attach sentinel are initialized in `nvme_ist_start()` before client service switches to interrupt mode. | No initial unmask; the IST waits, drains both CQs until quiet, then unmasks. | One outstanding command at a time; submitter and IST synchronize with each gate mutex/condvar, which also guards the CQ head and phase. A submitter whose wait times out looks at the CQ once itself; once the controller has failed the IST takes no more completions, and detaches if it wakes again. |
| `userland/dev-serial-8250/main.c` | UART MMIO, RX buffer, I/O-service dispatch, side-channel connection, and notification handler are ready before the IST starts. | The shared IST (`serial_ist()` in `userland/dev-serial-common/serial.c`) drains RX once after attach and before first unmask. | IST-only RX producer, dispatch-thread consumer through the raw RX ring in `serial.c`; notification wakes the consumer. |
| `userland/dev-serial-sifive/main.c` | UART MMIO, RX buffer, I/O-service dispatch, side-channel connection, and notification handler are ready before the IST starts. | The shared IST (`serial_ist()` in `userland/dev-serial-common/serial.c`) drains RX once after attach and before first unmask. | IST-only RX producer, dispatch-thread consumer through the raw RX ring in `serial.c`; notification wakes the consumer. |
| `servers/roottask/path/devtext-rx.c` | UART mapping and the watcher's semaphore are ready before the IST starts; the IST sets up the RX FIFO, on its own stack, after attach and before it takes the UART, and sets IER to RX data only. On hand-off the IST and the new driver do not exclude each other on IER: an IST write just after its state check can land after the driver has set IER up. | Attaches with `RTMUX_INTR_FLAGS_NO_UNMASK`, drains RX once, then `interrupt_wait(RTMUX_INTR_WAIT_FLAGS_UNMASK)` makes the first unmask. | IST-only producer of the RX FIFO (`sys/byte-fifo.h`); the `/dev/text` watcher, under `text_mutex`, is its consumer, and a semaphore post wakes it. Once `devtext_rx_irq()` is false (SBI polling fallback), nothing takes what is left in the FIFO. |
| `servers/pci/dwmsi.c` | DBI mapping, target PA, MSI address registers, status clear, mask, and enable registers are programmed before the demux IST starts. | No initial unmask; the demux IST waits, drains/acks all pending MSI bits, then unmasks. | Single demux IST owns MSI status drain; vector allocation bitmap is protected by `dwmsi_mtx`. |
| `servers/lkl/virtio.c` | Virtio MMIO mapping, IRQ vector, netdev lock/condvar, and LKL netdev state exist before the IST reports `irq_ready`. | `interrupt_wait(...UNMASK...)` arms the source; after wake the IST ACKs virtio interrupt status before broadcasting waiters. | Netdev state is protected by `rtnd->lock`; LKL consumers wake through the condition variable. |

## Current Driver Pattern

Canonical examples:

- `userland/dev-nvme/nvme-ist.c`: attach, raise priority, wait, drain
  completion queues, unmask.
- `userland/dev-serial-common/serial.c`: the serial IST shared by
  `dev-serial-8250` and `dev-serial-sifive` drains UART status (each driver's
  `uart_drain_rx()`) and unmasks.
- `servers/pci/dwmsi.c`: MSI demultiplexing in user space.

## Notification/Event Tradeoff

Use direct IST wakeup when one driver thread owns the device.  Use notifications when
completion must fan out to another I/O-service thread or subsystem.  Use
`__interrupt_attach_event()` only for simple event delivery where the hard-IRQ
constraints above are still satisfied.

RTMux does not have Linux softirqs or kernel workqueues.  Do not add identifiers
named `softirq_*`, `workqueue_*`, or `kthread_*` for driver follow-up work
unless RTMux implements those exact semantics.

## Unified async wait

A server thread blocks once on a channel with MsgReceive (or the notification
variant) and wakes on any source that lands on that channel send_queue: client
messages, pulses, and timer sigevents, all priority-ordered by pril_add. An IRQ
can join that same queue: interrupt_attach_event registers the IRQ as a
SIGEV_NOTIFICATION sigevent (embedded by value in the interrupt object), and on
fire the trap path calls sigevent_deliver_inline, which delivers a notification
onto the target channel send_queue exactly like a pulse. So one MsgReceive loop
can service messages, pulses, timers, and a channel-routed IRQ together.

This is an ergonomics and fan-out option, not a replacement for the dedicated
low-latency path. interrupt_wait with STATE_INTR stays the default for hard-RT
IRQs: a channel-routed IRQ cannot preempt a handler already running in a
single-threaded server, it waits its turn in the receive loop, so it carries the
receive-loop latency rather than the direct IST wake latency. Choose the
channel-routed form only when the server accepts that latency in exchange for one
unified wait. The authority is identical on both paths: routing an IRQ onto a
channel uses the same delegated IRQ authority (the IOPRIV check on the attaching
thread) as interrupt_wait, with no new ambient path to a channel.

Priority order is preserved: a delivered IRQ notification enters send_queue at
its sigevent priority through pril_add, so a high-priority IRQ is dequeued ahead
of a lower-priority queued pulse or message and does not sit behind it.

Fixture and measurement (section 15 P3): tests/userland/rt-latency/irq-notify.c
exercises this with a genuine hardware interrupt rather than a synthetic call. It
uses the QEMU virt goldfish-rtc alarm as an isolated, self-triggerable IRQ source
(IRQ 11, MMIO 0x101000), delegated to the probe by the virtio-mmio resource
server as RTMUX_DEVICE_GOLDFISH_RTC through the same delegated-capability path a
UART driver uses. The RTC is isolated from the OpenSBI firmware console and the
kernel reads it only once at boot for wall-clock time, so a userland owner of its
alarm IRQ does not collide with anything. The probe attaches the alarm two ways
and asserts three things: the SIGEV_NOTIFICATION channel path delivers the IRQ as
a notification carrying the exact code and value it was attached with (the
unified receive works with a real IRQ); a higher-priority IRQ notification is
dequeued ahead of a lower-priority pulse already queued on the same channel
(priority order honored); and the dedicated interrupt_wait path wakes on the same
IRQ. Every wake must also find the level masked by the dispatch;
`--mode irq-notify-hold` holds the dispatch open after delivery, on a debug-inject
kernel, to force a receiver on another hart to run inside that window. The same
mode then holds the interrupt hand-overs open: a dispatch held after it loaded
an exiting IST, across the exit's hand-over to a waiting heir, and a claim held
before its intr_slock section, across the level's last detach and across a
detach and an attach. It also holds a delivery to an heir on another hart before
it marks the interrupt pending, until the heir has entered its wait and switched
away: the delivery looks at the heir's state again after its mark, fenced
against the wait's own look, takes the mark back and claims the wait, so the
heir wakes once (20 rounds). An IST woken and then ended by a kill
before it returned to user mode passes that interrupt to its heir, and one that
took it to user mode before it exited does not (`RTMUX_ITF_INTR_WOKEN`, set when
a wait ends on an interrupt and cleared as the thread resumes in user mode).
Only an interrupt of a process-wide attachment is passed on, and at most one:
the pending mark and the woken flag each carry a bit recording that
(`RTMUX_FLG_THR_INTR_PROCESS`, `RTMUX_ITF_INTR_WOKEN_PROCESS`). An interrupt
does not name which attachment raised it, so the heir is woken on the moved
attachment it looks up, or another process-wide one it holds. An IST holding one
attachment of each kind is delivered one of them, a second attachment's
interrupt standing in on the debug kernel for a source nothing drives, and is
ended while woken, marked pending, or both: the waiting heir takes one interrupt
for the process-wide attachment and none for the IST's own, and takes one where
the wake and the mark are of different kinds (20 rounds each).
The delivery to an heir is also made to meet the heir's take of the pending
mark step by step, as the heir begins to wait: the delivery takes its mark back,
loses the claim of the wait to the heir and marks again, and the heir, whose take
waits for that mark, gets the interrupt once (20 rounds). And a
child whose exited, unjoined main thread comes first in its thread vector hands
a process-wide attachment past that thread to a live one, the kernel counting
the dead thread the pick passed over (20 children). The probe runs as its own qemu-regress mode
(scripts/qemu-regress.sh --mode irq-notify) rather than as an rt-check stage, so
its blocking IRQ waits carry their own isolated timeout and cannot stall the
shared rt-check gate.

Both wake latencies are reported but not gated. Under QEMU/TCG the absolute value
is inflated by host descheduling and is noise-dominated (it varies run to run and
the two paths land within the same noise band), the same caveat as every other
section 18 measurement block. The durable, design-level fact, not the QEMU
number, is that the channel-routed path carries one extra receive-loop hop over
the direct IST wake; a clean absolute comparison shares the real-hardware
measurement gate with the physical-board GPIO fixture. The probe runs at a
realtime priority so its own scheduling delay does not pollute the measurement
and so an earlier rt-check stage's leftover threads cannot starve it.

## Notification delivery allocation contract

Every pulse, IRQ sigevent, and timer sigevent that finds no waiting receiver is
queued on the channel send_queue as a notification entry. The entry storage and
the behavior under memory pressure are audited here, because a hard-RT wakeup
must not depend on a delivery-time allocation that can fail.

Implemented behavior (§15 P2): IRQ and timer SIGEV_NOTIFICATION delivery is now
allocation-free after attach. The notification pool (a soul list) carries a
reserved-soul floor, soul_t.reserved. A SIGEV_NOTIFICATION source grows the pool
and bumps the floor by one at attach or create (object_reserve); attach or create
fails if the pool cannot grow, so the failure is reported to the caller once
rather than lost at fire time. At delivery the source draws from the floor
(object_alloc_reserved), which never grows the heap and bypasses the per-process
ceiling, so it cannot fail under memory pressure. Non-realtime allocation keeps
(total - used) above the floor, growing rather than dipping in, and object_free
never returns a soul to the heap while doing so would drop free below the floor,
so the reserved souls stay available for the realtime sources.

A thread is such a source too. `thread_create` reserves one soul for the
thread's unblock notification (`RTMUX_ITF_UNBLOCK_RESERVED`), and the thread's
reap gives it back. A signal, timeout or destroy that ends the thread's reply
wait on a channel asking for unblocks can then always queue the notice. An
unblock never folds into another entry, so it is queued without walking the send
queue. A request that ends without the server's answer (a `_FORCE_NO_UNBLOCK`
end, a dying process's destroy, or an exec's second destroy pass, which ends the
reply waits of the threads its first pass destroyed) frees a notice still queued
for it (`msg_request_drop_unblock`; on a channel being destroyed the drain frees
the queue and the helper only clears the thread's mark), so a thread never holds
two and the server never receives one whose rcvid a thread of the new image may
hold for its own request. A thread made at boot, and a request on a network
connection, whose notice goes to the remote IPC service, still queue theirs from
the ordinary pool.

One reserved soul per source suffices because delivery coalesces to at most one
queued entry per source. notification_add_reserved scans the whole send_queue for
the source's (code, value, id) identity instead of only the priority-bucket tail,
so a source queued behind a same-priority peer still folds onto its existing entry
rather than allocating a second. A resolved-priority change reinserts the entry at
the new priority; the entry is never reallocated for a repeat fire.

| Producer | Attach-time storage | Delivery context | Queue entry storage | Bound | Overflow |
| --- | --- | --- | --- | --- | --- |
| IRQ via SIGEV_NOTIFICATION (interrupt_attach_event) | sigevent copied by value into the interrupt object; one reserved notification soul (nresv) | trap path, sigevent_deliver_inline then notification_deliver | drawn from the reserve at delivery (object_alloc_reserved), or coalesced by count | one queued entry per source, count to _NOTIFICATION_COUNT_MAX | allocation-free; at the count ceiling the fire folds (count saturates), never dropped, never a second allocation |
| Timer via SIGEV_NOTIFICATION (timer expiry) | sigevent by value in the timer object; one reserved notification soul (nresv) | expiry drains a per-CPU deferred (event, thread, reserved) buffer after releasing timer_wheel_slock, then notification_deliver | drawn from the reserve at delivery, or coalesced by count | one queued entry per source | same as IRQ |
| Async server pulse (MsgSendPulse / notification send) | none reserved | the sending thread context | allocated per send from the notification pool | per-process notification pool limit | send returns an error to the caller (not a hard-RT wakeup source) |

Teardown releases the reservation only after any in-flight delivery of that source
has finished, so lowering the floor cannot strand a live source's reserved slot.
The IRQ detach path calls intrevent_flush (waits for in-flight IRQ handlers)
before object_unreserve. The timer path defers each fire by value into a per-CPU
buffer, and timer_free does not wait for it to be delivered. Every batch is the
boot hart's, since timer_expiry runs only there, so timer_free reads that hart's
batch count under timer_wheel_slock: 0 means no fire of the timer is undelivered
and the reservation goes back at once; otherwise it is added to an owed count
under the same lock. The end of the batch clears the count and takes the owed
count in one critical section of that lock, and gives the reservations back with
one soul_slock hold after the unlock. The destroyed timer is already off the
wheel, and a batch's count cannot be read while its walk holds the lock, so a
later batch never holds a fire of it. `syscall_testing --timer-free-held` (the
debug-inject stage) holds the boot hart at the delivery of an armed notification
timer's recorded fire for 50 ms and, on another hart meanwhile, deletes that
timer: the delete must succeed within 20 ms, well short of the hold, the
reservation must still be counted inside the hold, and it must be back once the
fire is delivered. The hook stamps the hold's start and end, and an attempt
counts only when they bracket the delete and the read. It covers one delete
against one held batch, not a delete racing a batch's end or a second batch.

At the coalesce ceiling the entry saturates (the fire folds into the existing
count) rather than being overwritten, so an unhandled event is never silently
replaced; queue-full is deterministic. Only the async pulse path keeps allocating
at send time, and that path already reports failure to the calling server, so it
is not a hard-RT wakeup source.

## Reading the IRQ flush watchdog report

In an SMP debug-inject build with assertions enabled, the one-second
`intrevent_flush` watchdog writes a header and one row per hart. Divide
`waited_ticks` by `ticks_per_sec` to get the elapsed time in seconds.
Each row samples that hart independently. `intr_nest` gives its counted
interrupt depth. `level`, `ist_pid`, and `ist_tid` identify the current
interrupt level and IST wake target when available. An absent field reads
as −1. An “interrupt context updating” row means the snapshot overlapped
a change of context on that hart.

`timer_delta` counts guest timer entries since the baseline at
`timer_baseline_ticks` into the wait. A value of −1 means the watchdog
missed its baseline window. A zero establishes only that the guest timer
counter stayed unchanged during the sample. Attributing that interval to
host descheduling also requires host scheduling evidence for the same hart.

## Tracepoints

Interrupt latency claims require two trace events:

- hard-IRQ claim/mask/record entry, emitted from the trap-side interrupt path;
- IST dispatch observation, emitted when `interrupt_wait()` returns to the
  attached user-mode IST.

Current kernel hook names are `_TRACE_IRQ_CLAIM()` and
`_TRACE_IST_DISPATCH()`.  With `CONFIG_INSTRUMENTATION=y`, they emit INT-class
`irq_claim` and `ist_dispatch` records; host tools name those records in the CTF
export and scheduler summary.  The dispatch record carries IST pid/tid, so
current correlation is per attached IST rather than per IRQ id on that endpoint.

The measured interval is trap entry to IST dispatch.  Driver drain time is a
separate IST budget and must be measured around the driver's drain loop and
`__interrupt_unmask()`.

### Blocked-IST slow path coverage

`_TRACE_IST_DISPATCH()` fires from `ksys_interrupt_wait()` on the three paths
where it is reachable in IST thread context:

- the `RTMUX_FLG_THR_INTR_PENDING` fast path (IRQ already pending when
  `interrupt_wait()` is entered);
- the pending-bit checks under the local dispatch lock: one before the next
  thread is chosen and one after. Choosing can drop the lock, and with it the
  interrupt mask, to look at other harts for a thread to steal; the second
  check runs with the lock held through the switch away from the pinned IST;
- the normal blocked return after an IRQ wakes a `STATE_INTR` thread and the IST
  resumes from `block()`.

The scheduler-side hook in `mark_running_default()` also observes `STATE_INTR`
threads as they transition to running.  The syscall-side blocked return is the
contract endpoint for host trace correlation, so no queue, worker thread, or
resident trace buffer is added.

## Interrupt thread priorities

The shared header `internal/include/sys/priority-bands.h` assigns priority 21
to device interrupt threads and 22 to the PCI interrupt demultiplexer. The
serial IST also sends its receive notification at 21. On a terminal-generated
interrupt, quit or suspend, roottask passes the dispatcher's effective priority
to the foreground process's signal thread. The loan lasts until the next
receive and is bounded by the device IST band and the configured unprivileged
ceiling. Ordinary signals use the system thread's fixed priority. A spawned
process starts with its requested scheduling attributes. Priorities above the
unprivileged ceiling require scheduling authority in both the parent and the
resolved executable's manifest grant.

`make check-driver-priorities` checks service sources and numeric-priority
fixtures. `make check-serial-priority` times Ctrl-C against a foreground FIFO
priority-15 job on one hart and verifies its shell status and the priority of
an ordinary signal handler.
