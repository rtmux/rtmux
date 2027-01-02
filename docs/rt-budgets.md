# RTMux Realtime Budgets

This file records realtime service-level objectives and the tests expected to
measure them.  Values are initial engineering budgets, not compliance claims.
They must be replaced with measured platform numbers before RTMux advertises
realtime POSIX coverage.

Unless a block says otherwise, "the reference host" below is the Linux
multi-core host that runs these gates with `qemu-system-riscv64` 8.2.2 (virt,
multi-threaded TCG, up to 8 vCPUs, 256 MB); each block's `target:` field records
the exact configuration of that run.

| Class | Initial budget | Measurement owner | Platform | Gate |
| --- | --- | --- | --- | --- |
| Hard IRQ claim/mask/record | measured, absolute FU740-gated | hard-irq claim to ist dispatch block below (tracelogger-irq) | qemu-only PB-TIMER-RDTIME, PB-INTC-PLIC | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| Interrupt-to-IST dispatch | measured, absolute FU740-gated | hard-irq claim to ist dispatch block below (tracelogger-irq) | qemu-only PB-TIMER-RDTIME, PB-INTC-PLIC | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| IST drain-before-unmask | measured, TCG-dependent | NVMe IST drain-before-unmask block below (CONFIG_MEASURE_IST_DRAIN) | qemu-only PB-INTC-PLIC, PB-DMA-COHERENT, PB-MMIO-ORDER | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| High-priority periodic wake jitter | under 250 us on QEMU baseline | cyclictest analogue | qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| Timer expiry error | under 250 us on QEMU baseline | timer-jitter test | qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| Mutex uncontended lock/unlock | measured, TCG-dependent | uncontended mutex lock/unlock blocks below (mutex-uncontended) | qemu-only PB-TIMER-RDTIME | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| Mutex contended wake | measured, TCG-dependent | contended prio_inherit mutex wake block below (mutex-wake) | qemu-only PB-TIMER-RDTIME | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| Priority-inheritance boost span | measured, TCG-dependent | prio_inherit boost-to-restore span block below (tracelogger-pi) | qemu-only PB-TIMER-RDTIME | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| Per-kernel-call kernel-side cost | measured, absolute FU740-gated | per-kernel-call cost blocks below (tracelogger-kcall) | qemu-only PB-TIMER-RDTIME | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| LKL host-op wait | measured, TCG-dependent | LKL host-op wait-span block below (tracelogger-lkl-fsd/netd) | qemu-only PB-TIMER-RDTIME | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| Message round trip | under 100 us same CPU, under 250 us cross CPU | send/receive/reply benchmark | qemu-only PB-TIMER-RDTIME | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| Periodic task lateness under abuse | 20 ms QEMU functional budget, no miss in 10 000 periods; hardware budget open (1 000 000 periods on a named board) | periodic task lateness under abuse blocks below (`make check-rt-abuse`) | qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET | observation-only: guest-time lateness under abuse, non-blocking lane |
| Periodic task lateness over a soak | 115 ms QEMU functional threshold on one hart, no miss over the soak (not a 1 ms real-time claim: the period is 1 ms, the threshold bounds the emulator; the soak reports p50/p99/max and the longest late run) | periodic task lateness over a soak block below (`make check-soak`, `make check-laps LAPS_MODE=soak LAPS=8`) | qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET | observation-only: guest-time soak on the instruction-count clock, whole-run lateness rather than one path's count, nightly |
| Merge into a live cached page (`KPAGE_MERGE`) | one 4 KiB page per call; a pending preemption waits for at most one piece of 256 bytes (64 compare-and-swaps), and interrupts are off around one attempt of one compare-and-swap at a time; a thread that stores to the same word without a pause can make them fail, and roottask gives up after 1000 calls in a row that changed nothing (a growth fails with `EAGAIN`, a zeroing leaves the rest of the page) | bound by construction (`kernel/ext/as-memcpy.c`, `scripts/preempt-inventory.txt`); no time sample in any lane: the interrupts-off counter of `rt-check-instr` times spin-lock holds and the trap and idle-exit windows that open it themselves, and the call is in neither | qemu-only PB-TIMER-RDTIME | observation-only: a bound by construction, not a time |
| Refresh a cached file page in place (`KPAGE_REFRESH`), and a store that meets it | one 4 KiB page per call, not preempted: two walks of at most `PAGE_REFRESH_ALIAS_MAX` (16) tracked entries and the merge of the page from a kernel copy (16 pieces of 256 bytes, 64 compare-and-swaps each at most) under `as_slock` with interrupts off; between them, with no lock held, one TLB shootdown per address space marked and one transfer step of each other hart (`XFER_STEP_BYTES`, 8 KiB), both waits letting interrupts in on every pass and cut at `KREFRESH_WAIT_US` (2 ms), after which the access goes back with no merge (`EAGAIN`); roottask makes a timed-out call again, 4 calls in all (`KREFRESH_CALLS`). No writer waits for a refresh: a user or `SUM` store through a marked entry, a transfer that meets the mark, and a robust hand-off or a dead owner's cleanup break the mark, at the cost of one `as_slock` hold and one entry update per page broken, at most 32 in a transfer step (`page_refresh_break`), and the refresh then merges nothing (`EBUSY`) | bound by construction (`kernel/mm/page-refresh.c`, `scripts/preempt-inventory.txt`); no time sample in any lane | qemu-only PB-TIMER-RDTIME | observation-only: a bound by construction, not a time |
| LKL request round trip | under 2 ms on QEMU baseline | `lkl-measure` and traced `lkl-fsd`/`lkl-netd` QEMU rows; FU740 rows required before hardware claims | qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT | observation-only: wall-clock rdtime on shared QEMU TCG, non-blocking lane |
| Null kernel call instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Null kernel call instruction count |
| Same-priority yield round trip instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Yield round trip instruction count |
| Direct message round trip instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Direct message round trip instruction count |
| Direct message round trip, server below the client, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Direct message round trip, server below the client, instruction count |
| Notification send and receive instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Notification send and receive instruction count |
| Semaphore wait and post between two threads instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Semaphore wait and post between two threads instruction count |
| Channel create and destroy instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Channel create and destroy instruction count |
| Message queue send and receive instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Message queue send and receive instruction count |
| Connection attach, detach and reap instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Connection attach, detach and reap instruction count |
| Connection attach and detach on one channel instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Connection attach and detach on one channel instruction count |
| Connection attach, capability mint and detach instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Connection attach, capability mint and detach instruction count |
| Thread create and join instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Thread create and join instruction count |
| Contended mutex wait and wake instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Contended mutex wait and wake instruction count |
| Stepped message transfer instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Stepped message transfer instruction count |
| Reply-blocked client claim instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Reply-blocked client claim instruction count |
| Direct message round trip of 64 bytes instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Direct message round trip of 64 bytes instruction count |
| Direct message round trip of 1024 bytes instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Direct message round trip of 1024 bytes instruction count |
| Direct message round trip of 4096 bytes instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Direct message round trip of 4096 bytes instruction count |
| First FP instruction of a new thread instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: First FP instruction of a new thread instruction count |
| Signal sent to the process itself through roottask instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Signal sent to the process itself through roottask instruction count |
| Semaphore round trip on a shared sync chain instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Semaphore round trip on a shared sync chain instruction count |
| Anonymous mmap of 256 KiB instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Anonymous mmap of 256 KiB instruction count |
| Anonymous munmap of 256 KiB instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Anonymous munmap of 256 KiB instruction count |
| Message round trip to another process instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Message round trip to another process instruction count |
| Signal sent to the calling thread within libc instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Signal sent to the calling thread within libc instruction count |
| Timer disarm of the earliest timer, 1 other armed, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer disarm of the earliest timer, 1 other armed, instruction count |
| Timer disarm of the earliest timer, 16 others armed, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer disarm of the earliest timer, 16 others armed, instruction count |
| Timer disarm of the earliest timer, 128 others armed, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer disarm of the earliest timer, 128 others armed, instruction count |
| Timer disarm of the earliest timer, 1024 others armed, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer disarm of the earliest timer, 1024 others armed, instruction count |
| Timer disarm of a timer behind 1024 others, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer disarm of a timer behind 1024 others, instruction count |
| Timer arm into the middle of 1 other, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer arm into the middle of 1 other, instruction count |
| Timer arm into the middle of 16 others, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer arm into the middle of 16 others, instruction count |
| Timer arm into the middle of 128 others, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer arm into the middle of 128 others, instruction count |
| Timer arm into the middle of 1024 others, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer arm into the middle of 1024 others, instruction count |
| Timer arm into the middle of 1024 others in its slot, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer arm into the middle of 1024 others in its slot, instruction count |
| Timer expiry walk, a burst of 51 fires, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer expiry walk, a burst of 51 fires, instruction count |
| Timer expiry deadline rebuild after a burst of 51 fires, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer expiry deadline rebuild after a burst of 51 fires, instruction count |
| Timer expiry delivery of a burst of 51 fires, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer expiry delivery of a burst of 51 fires, instruction count |
| Timer expiry walk of a full wheel rotation, 1024 armed, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer expiry walk of a full wheel rotation, 1024 armed, instruction count |
| Timer expiry deadline rebuild after a full wheel rotation, 1024 armed, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer expiry deadline rebuild after a full wheel rotation, 1024 armed, instruction count |
| Timer expiry delivery after a full wheel rotation, 1024 armed, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer expiry delivery after a full wheel rotation, 1024 armed, instruction count |
| Timer expiry walk of a burst of 51 periodic fires, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer expiry walk of a burst of 51 periodic fires, instruction count |
| Timer expiry deadline rebuild after a burst of 51 periodic fires, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer expiry deadline rebuild after a burst of 51 periodic fires, instruction count |
| Timer expiry delivery of a burst of 51 periodic fires, instruction count | exactly the recorded count, ten identical samples | instruction-count gate blocks below (`make check-icount-gate`) | qemu-only PB-TIMER-RDTIME | gated: Timer expiry delivery of a burst of 51 periodic fires, instruction count |
| Spawn of a program with and without 8 MiB of untouched bss, instruction count | measured; reported, not a budget | Spawn and untouched bss section below (`make check-icount-gate`, `info spawn-bss-0` and `info spawn-bss-8m` lines) | qemu-only PB-TIMER-RDTIME | observation-only: a spawn's count moves by tens of thousands of instructions between samples, so fewer than ten of forty agree on the lowest |
| Timer wake lateness on a non-boot hart while another hart works the shared timer wheel | measured, TCG-dependent; reported, not a budget | Timer Wheel Coupling section below (`timer-coupling`) | qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET | observation-only: four-hart TCG lateness that goes with another hart's wheel arms and disarms, reported |

## Measurement Block Format

Measured entries must use this exact fenced block shape so
`make check-rt-budgets` can reject free-form aspirational numbers:

```rt-budget
class: interrupt-to-ist dispatch
command: tests/userland/rt-latency/rt-latency 10000 1000000 60
config-hash: unknown
target: qemu-system-riscv64 virt
platform: qemu-only PB-TIMER-RDTIME, PB-INTC-PLIC
opensbi: unknown
kernel-git-sha: unknown
samples: 0
max-ns: 0
p99-ns: 0
budget-ns: 0
histogram-artifact: artifacts/rt/unknown.txt
```

Every block carries a `platform` field, `<class> PB-ID[, PB-ID...]`, citing the
hardware assumptions the number rests on in `docs/platform-boundary-contracts.md`.
All measured blocks here are `qemu-only`: no block is hardware evidence until an
FU740 run fills one in.  `make check-rt-budgets` checks the field's syntax and
`make check-platform-boundary-contracts` resolves the ids.

Blocks with `unknown` fields or zero samples are acceptable only
while no release claim cites them.  Release notes must cite measured blocks.
Blocks that include `budget-ns` are enforced by `make check-rt-budgets`: both
`max-ns` and `p99-ns` must be less than or equal to that ceiling.
A block that counts events rather than timing them says `unit: count` and
carries `max-count`, `p99-count` and `budget-count` in place of the three `-ns`
fields, under the same rules; a block without it takes no `-count` field.

A published worst-case figure states the conditions it was taken under in an
`rt-conditions` block beside its `rt-budget` block:

```text
class: the class of an rt-budget block in the same file
board: the machine: QEMU version and accelerator, or the named board
harts: how many harts ran, a positive integer
load: what else ran, and the host load for a figure taken on a shared host
duration: a count first: 10000 periods of 1000000 ns
method: how the figure is measured, from what clock, in which source
instrumentation: none, or the instrumentation the kernel was built with
max-ns: the worst case
p99-ns: optional
budget-ns: optional; max-ns must not exceed it
```

`make check-rt-budgets` requires every field but `p99-ns` and `budget-ns`: a
p99 alone does not publish a worst case. Conditions for a class no `rt-budget`
block measures are refused, as are conditions whose `max-ns`, `p99-ns` or
`budget-ns` differ from that block's or that the block does not carry.
Conditions for a `unit: count` block take `max-count`, `p99-count` and
`budget-count` in their place, and an `-ns` field there is refused. A measured
block without conditions is still accepted: the older rows predate the rule.
Generated trace budgets use raw `lkl-measure` rows when present; scheduler CSV
rows remain the fallback and diagnostic histogram source.

Performance-oriented patches that claim lower latency, higher throughput, smaller
footprint, or better scalability must add a before/after evidence block:

```text
claim: short description of the claimed win
metric: p99 latency, max latency, throughput, footprint bytes, or operation count
command: reproducible command used for both baseline and result
config: target, CPU count, relevant config hash, and host if applicable
baseline: measured before value plus artifact or commit
result: measured after value plus artifact or commit
rollback-threshold: maximum tolerated regression or condition that reverts the change
```

`make check-rt-budgets` rejects malformed `perf-evidence` blocks. If a change
cannot fill in the baseline/result fields, remove the performance claim and land
the mechanism as an unmeasured functional change.

## Development Builds

Some measurements below were taken on revisions from the development history
that the published history does not hold. Each is named here by the subject of
its last change. A run on a published revision repeats the method, not the
recorded timings.

| Name | Last change |
| --- | --- |
| build 1 | Test kills and execs during held file MAPs |
| build 2 | Reserve a process thread slot before creating the thread |
| build 3 | Account for the focused channel teardown mode in CI coverage |
| build 4 | Serialize thread stop requests with pending-stop clears |
| build 5 | Measure exit cleanup against historical and current baselines |
| build 6 | Measure when the last thread joins the exit batch |
| build 7 | Charge a blocked sporadic thread before releasing its wait lock |
| build 8 | Keep a process stop that lands during a continue |
| build 9 | Identify the loader operation behind a failed spawn |
| build 10 | Exclude two timeout state flags from bound discovery |
| build 11 | Stop message parts from crossing into another frame |
| build 12 | tests: keep PI cycle workers inside their fixture lifetime |
| build 13 | sync: close owner registration before scanning dead-thread waiters |
| build 14 | sched: avoid redundant locks on untimed waits and non-sporadic reschedules |
| build 15 | test: hold the steal window open and count empty-queue steal locks |

## Baseline Measurements

These are engineering baselines from `make check-rt` on QEMU.  They are not
hardware realtime compliance claims.

```rt-budget
class: high-priority periodic wake jitter
command: make check-rt (guest: rt-latency 100 1000000 60)
config-hash: sha256:16bcbe77b4638664c34e855848a6cd21f8b2185b21b48b49987387e1cb5b2cb3
target: qemu-system-riscv64 11.0.1 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: a16c0d1d852cb58e3dc969aa4f52a1bb7f5660dc
samples: 100
max-ns: 1000000
p99-ns: 1000000
histogram-artifact: artifacts/rt/qemu-virt-rt-check.txt
```

The hard-IRQ to IST-dispatch span below is the kernel-internal interval from the
trap-entry IRQ claim tracepoint to the IST-ready dispatch tracepoint, paired by
the receiving IST process. It is driven by a genuine hardware interrupt: the
tracelogger-irq mode runs the irq-latency fixture, which delegates the QEMU virt
goldfish-rtc alarm, attaches its IRQ as a dedicated IST, and fires fifty armed
alarms while draining the kernel trace ring, so rt-trace-irq reports the span (in
nanoseconds, scaled by the syspage cycles_per_sec) from real IRQ_CLAIM and
IST_DISPATCH records rather than a prose estimate. Under CPUS=8 TCG the span runs
138.7 us at the min and 165.7 us at the p50, with a p99/max tail of 829.7 us over
49 samples.

These replace an earlier capture that read a 43 ms min and a 50 ms p50, with a
max between 253 ms and 15 s depending on the run, and that attributed the floor to
TCG virtual-time descheduling across eight harts. That attribution was wrong: the
trace ring stamped events with the CYCLE counter while the consumer scaled by the
TIME counter's rate, inflating every ring-derived figure by about 300 on the reference host.
See the priority-inheritance boost-span section for the full diagnosis. The floor
is still not IRQ hardware latency, and the tail is still a TCG outlier, so the
absolute hardware budget stays FU740-gated and no budget-ns ceiling is asserted
here; but the numbers are now real nanoseconds rather than host-TSC counts
mislabelled as such, and the tail is three orders of magnitude smaller than what
was published. The measured artifact plus the fixture replaces the former bare
under-10-us and under-100-us prose.

```rt-budget
class: hard-irq claim to ist dispatch
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-irq --keep-logs (guest: irq-latency, 50 goldfish-rtc alarms)
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-INTC-PLIC
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the time-CSR correction in this change
samples: 49
max-ns: 829700
p99-ns: 829700
histogram-artifact: artifacts/rt/qemu-virt-tracelogger-irq.irq.csv
```

On 2026-12-03, two four-hart QEMU boots compared a baseline kernel with a
candidate that checks for deferred priority work before returning to
user mode from an IRQ or a fast syscall. Both ran
`CPUS=4 scripts/qemu-regress.sh --mode tracelogger-irq --keep-logs`.
Each completed 50 RTC alarms with zero early wakes and zero timeouts.
The trace decoder paired 49 IRQ claims with IST dispatches in each boot and
reported one unmatched claim and one unmatched dispatch in each.

| Kernel | Alarm seed | Wake p50 / max (µs) | IRQ claim to IST dispatch p50 / max (µs) |
| --- | ---: | ---: | ---: |
| Baseline | 1796282726773555493 | 462.242 / 4,851.142 | 2,935.2 / 22,059.4 |
| Both return checks | 1796282937421699977 | 384.482 / 8,482.099 | 2,768.4 / 26,311.8 |

Both reported p50s fell and both maxima rose in this pair. With one boot per
kernel, different alarm sequences and a heavily loaded host, these samples
leave the effect of the change on IRQ latency unresolved.

Three further four-hart pairs used a common initramfs and identical alarm
delays within each pair. Each boot completed all 50 alarms and yielded 49
paired IRQ spans. The baseline ran first in each pair. Times are in ms.
For the 50 wakes, this table averages the two middle samples. The guest
wake p50 in the preceding table uses the upper middle sample.

| Seed | Wake median / max, baseline | Wake median / max, candidate | IRQ claim to IST dispatch median / max, baseline | IRQ claim to IST dispatch median / max, candidate |
| ---: | ---: | ---: | ---: | ---: |
| 162001 | 0.4262 / 8.8964 | 0.4480 / 7.6255 | 2.7693 / 19.4364 | 2.9397 / 18.4812 |
| 162002 | 0.4164 / 5.2189 | 0.4663 / 14.3596 | 2.9896 / 95.5607 | 2.9781 / 15.6194 |
| 162003 | 0.4354 / 10.7833 | 0.4444 / 6.9813 | 2.7617 / 16.2628 | 2.9142 / 30.7001 |

Candidate wake medians rose by 21.8, 49.9 and 8.9 µs, respectively.
The IRQ-span medians moved in both directions. Fixed run order and shared
host scheduling (load averages of 97–100 at launch) limit attribution.

A second series ran both orders for each seed on the same images. The table
gives the candidate median minus the baseline median in µs. Each of the
12 fresh boots completed 50 alarms and yielded 49 paired IRQ spans. All
four boots for a given seed used the same 50 requested delays.

| Seed | Wake, baseline first | Wake, candidate first | IRQ span, baseline first | IRQ span, candidate first |
| ---: | ---: | ---: | ---: | ---: |
| 162001 | +5.5 | +41.8 | −2,067.4 | +23.2 |
| 162002 | −9.7 | −36.8 | +19.5 | −22.4 |
| 162003 | −34.5 | +25.4 | +596.7 | +769.4 |

The wake-median difference changed sign with run order for seed 162003.
Each seed and order has one pair on a shared host, so the effect of the
return checks on wake latency remains unresolved.

In a separate four-hart experiment, a passive observer timed each successful
`MsgCurrent` handoff from queueing the server's priority update to completing
it. A custom guest selector ran the VFS name-unlink detach and opener checks.
Each kernel ran ten boots with the same initramfs and 90-second timeout, first
the baseline, then IRQ-only, then both checks. All three builds configured
a 1 ms initial scheduling tick.

| Return sites checked | Completed boots | Completed boots with zero handoffs | Handoffs timed | Handoffs over 1 ms | Maximum enqueue to settle (µs) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Baseline | 10 | 2 | 16 | 1 | 2,422.3 |
| User IRQ | 8 | 2 | 18 | 2 | 45,819.4 |
| User IRQ and fast syscall | 8 | 1 | 17 | 0 | 327.5 |

For the one baseline handoff over 1 ms, 2,360.7 µs elapsed before the
direct IRQ return decision and 61.6 µs from that decision to settlement.
The two IRQ-only overruns took 45,819.4 and 38,239.1 µs from enqueue to
settlement. In both cases the observer recorded only a fast syscall return
on the matching frame before the kernel took the update off the queue.

In completed boots, all 18 IRQ-only handoffs used the fast syscall return.
All 17 observed handoffs with both checks used syscall dispatch and settled
within one tick. The observer recorded a pending flag on IRQ return in four
of 16 baseline handoffs and zero of 35 handoffs on the modified kernels.
Two boots of each modified kernel timed out before the observer dump.
Their cause and settle latencies are unknown. A subsequent exploratory
RTC boot per kernel completed all 50 alarms; these boots used different
seeds and are excluded from the matched-seed comparison.

On 2026-12-04, `syscall_testing --prio-busy-return` (a debug-inject lane
stage) timed the other case: a client leaves REPLY by timeout while a FIFO
thread spins in user mode on the boot hart, and the interrupt that finds the
server's settle queued returns as that thread's frame. The sampled return is
decided without the preemption request, so only the pending-settle check can
send it to the dispatcher. Sixty four-hart multi-threaded TCG boots each took
the sample, dispatched and settled, 0.9 to 17.8 ms after the queueing (median
1.8 ms, 7 within the 1 ms tick, host load average 38 to 60). Three
single-threaded boots with `-icount shift=1,sleep=off`, which changes the
guest clock model as well as the threading, settled in 6.8, 6.8 and 44.2 µs,
all within the tick. The pair does not isolate what makes up the
multi-threaded delays. These are QEMU observations, not a hardware bound.

IRQ wake-latency measurement method (Q26). The two IRQ fixtures, `irq-notify` and
`irq-latency`, share `tests/userland/rt-latency/rtc-probe.h`. Every attempt programs
the goldfish-rtc alarm a seeded uniform delay in [1, 10] ms ahead (xorshift64*; the
seed is printed on the first line of the run and replays with `--seed=N`), after the
alarm and asserted IRQ were cleared and before the vector is unmasked. Every blocking
wait (`MsgReceive`, `interrupt_wait`) carries a 1 s one-shot deadline. Each attempt
records the programmed alarm, the RTC before and after arming, and the RTC at wake,
and ends in exactly one outcome: `ok` (woke at or after the alarm), `early` (woke
before it) or `timeout` (deadline expired). An attempt is never retaken. The metric
is wake latency, the RTC at wake minus the programmed alarm, over the `ok` attempts
only; a normal run must report zero `early` and zero `timeout`. `irq-notify
--suppress-one` (`--mode irq-notify-suppress`) gates the IRQ of one attempt, chosen by
the seed, and must report exactly one `timeout` 1.0-1.1 s after arm, which proves a
lost IRQ is counted rather than hung on. Each attempt line also carries `armed`, the
RTC alarm status read at wake (0 once the alarm has fired), and `mask`, the level's
mask count once the attempt's alarm is cleared again (`irq-notify`; read by masking
once more and unmasking). A wake that reads `mask=0` ran before the dispatch masked
the level; the run fails on any such wake, since that interleaving left the next
attempt's IRQ masked (a `timeout` with `armed=0 mask=1`) and its fire latched until
the attempt after (an `early`). `--mode irq-notify-hold` (debug-inject kernel, four
harts) forces it: the channel receiver runs off the hart that takes the IRQ, and every
tenth channel attempt holds that hart in the dispatch after delivery until the
receiver's mask kcall, having read the count, releases the hold; the run also
requires that every hold ended on that release.

Measured under QEMU 8.2.2 virt TCG on a shared host (load average 20-27 on 64 cores),
seeds below, 50 `ok` samples per path and no `early` or `timeout`. Wake latency
(ns), `CPUS=4`, seed 1794408170220043909: channel notification min 180927, p50
355836, max 1966892; dedicated IST min 142142, p50 209931, max 430904. `CPUS=1`, seed
1794407931777612017: channel p50 429480, max 781543; IST p50 322609, max 613682.
`irq-latency` (`tracelogger-irq`) at `CPUS=4`, seed 1794408295777815345: p50 280806,
max 925964; at `CPUS=1`, seed 1794408155207299401: p50 211025, max 1238111. The
suppress run at `CPUS=4` (seed 1794408298866527777) timed out 1000735000 ns after
arm; at `CPUS=1` (seed 1794408159257148293) 1004861000 ns. These are QEMU figures: TCG
host descheduling inflates the tail, so the absolute hardware budget stays
FU740-gated and no `budget-ns` is asserted. `CPUS=8` on the reference host is not yet measured.

```rt-budget
class: irq wake latency channel notification
command: CPUS=4 scripts/qemu-regress.sh --mode irq-notify --keep-logs (guest: irq-notify, 50 seeded goldfish-rtc alarms, seed 1794408170220043909)
config-hash: sha256:b803d9fb492c4d826b124d1988cb45a1b60f0c93fdf84eecc8528464a8c663c1
target: qemu-system-riscv64 8.2.2 virt, 4 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-INTC-PLIC
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: d9094a70 plus the Q26 fixture change
samples: 50
max-ns: 1966892
p99-ns: 1966892
histogram-artifact: artifacts/rt/qemu-virt-irq-notify-cpus4.txt
```

```rt-budget
class: irq wake latency dedicated ist
command: CPUS=4 scripts/qemu-regress.sh --mode irq-notify --keep-logs (guest: irq-notify, 50 seeded goldfish-rtc alarms, seed 1794408170220043909)
config-hash: sha256:b803d9fb492c4d826b124d1988cb45a1b60f0c93fdf84eecc8528464a8c663c1
target: qemu-system-riscv64 8.2.2 virt, 4 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-INTC-PLIC
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: d9094a70 plus the Q26 fixture change
samples: 50
max-ns: 430904
p99-ns: 430904
histogram-artifact: artifacts/rt/qemu-virt-irq-notify-cpus4.txt
```

SiFive GPIO IRQ-to-IST fixture (hardware-pending): the physical-board GPIO
IRQ-to-IST pulse capture needs an FU740 and a logic analyzer, so it is board-gated
like the MEMPART window. The QEMU-tractable half is wired and validated: the
kernel publishes a sifive-gpio hwinfo node when the device tree carries
sifive,gpio0 (FU540/FU740), the virtio-mmio resource server delegates it as
RTMUX_DEVICE_SIFIVE_GPIO, and the gpio-latency fixture
(tests/userland/rt-latency/gpio-latency.c) requests that delegation through the
same authority path irq-notify uses for the goldfish-rtc alarm. QEMU virt has no
sifive,gpio0, so the delegation returns ENODEV and the fixture reports a clean
UNSUPPORTED skip and exits 0; a real IPC or delegation fault exits nonzero. Check:
make initramfs and scripts/qemu-regress.sh --mode gpio-latency, which passes on
QEMU virt only through the expected missing-device skip. The hardware pulse row
with max, p99, histogram, and board/timer configuration is filled in on FU740.
Use `scripts/fu740-gpio-latency.sh --runner '<board and analyzer command>'` for
that hardware run; the runner must append three serial-log lines:
`gpio-latency-board: ... FU740 ...`, `gpio-latency-timer: ...`, and
`gpio-latency-capture: samples=N max_ns=N p99_ns=N`.
`make check-fu740-smoke-scripts` validates the parser contract with synthetic
logs only; it is not hardware evidence and must not fill this FU740 row.

The dispatch-latency block below bounds the cost of the runqueue scan the
fully-preemptive claim rests on, so that claim carries a measured dispatch bound
and not only the preemption-checkpoint inventory. The scan lives in
kernel/sched/dispatch.c. Its local pick reads the highest runnable priority in
O(1) from the per-CPU dispatch bitmap, then descends at most NUM_PRI priority
levels; the per-priority queue walk only costs extra when several top-priority
threads carry a runmask affinity that excludes this hart, so runnable-thread count
at a priority is otherwise free (the ready queue is priority-indexed with an O(1)
head). Two paths add a hart-count term. select_cpu, which the wakeup runs before
enqueueing a readied thread, sweeps num_processors to choose the lowest-priority
hart to preempt (O(num_processors), plus a short walk of same-priority alternates
for run-CPU affinity). The steal phase, taken only when the local dispatch is
empty, sweeps num_processors remote dispatches. It reads each remote queue's
steal hints without its lock (whether anything is queued, a superset of the
harts a queued thread may run on, the highest queued priority, and whether this
hart's last scan there found nothing and no thread was queued since) and locks
only a queue the hints do not rule out; a locked queue is walked from its
highest priority down, so its bound is O(num_processors plus the entries on the
queues the hints let through). A walk that takes nothing rebuilds the hints, so
the next scan passes over that queue. The measurement is
the wake-to-dispatch probe (tests/userland/rt-latency/preempt-latency.c). The
syscall-context ipc reply-to-dispatch sample below is a local-pick dispatch
preceded by the select_cpu sweep: the reply keeps the client on its pinned hart,
so it exercises the O(num_processors) select_cpu path and the local pick but not
cross-hart steal. The timer source shows the hart-count term directly, its
same-hart max about 172 us rising to about 229 us cross-hart. Absolute values are
TCG-dependent, so they are reported, not gated by a budget-ns ceiling.

```rt-budget
class: dispatch latency, syscall-context reply-to-dispatch
command: CPUS=8 scripts/qemu-regress.sh --mode preempt-latency --keep-logs (guest: preempt-latency, ipc reply source, 200 wakes)
config-hash: sha256:69c3c9d942ef057b61ba19da648d72d45d6cf014b566cb1339f99d7be5150908
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 85b230acafb839b0dbef11b89bbfac568f87ba0a
samples: 200
max-ns: 60000
p99-ns: 46700
histogram-artifact: artifacts/rt/qemu-virt-preempt-latency.txt
```

```rt-budget
class: timer expiry error, 100000 ns interval
command: make check-rt (guest: timer-jitter 50 60)
config-hash: sha256:16bcbe77b4638664c34e855848a6cd21f8b2185b21b48b49987387e1cb5b2cb3
target: qemu-system-riscv64 11.0.1 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: a16c0d1d852cb58e3dc969aa4f52a1bb7f5660dc
samples: 50
max-ns: 1900000
p99-ns: 1900000
histogram-artifact: artifacts/rt/qemu-virt-rt-check.txt
```

```rt-budget
class: timer expiry error, 500000 ns interval
command: make check-rt (guest: timer-jitter 50 60)
config-hash: sha256:16bcbe77b4638664c34e855848a6cd21f8b2185b21b48b49987387e1cb5b2cb3
target: qemu-system-riscv64 11.0.1 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: a16c0d1d852cb58e3dc969aa4f52a1bb7f5660dc
samples: 50
max-ns: 1500000
p99-ns: 1500000
histogram-artifact: artifacts/rt/qemu-virt-rt-check.txt
```

```rt-budget
class: timer expiry error, 1000000 ns interval
command: make check-rt (guest: timer-jitter 50 60)
config-hash: sha256:16bcbe77b4638664c34e855848a6cd21f8b2185b21b48b49987387e1cb5b2cb3
target: qemu-system-riscv64 11.0.1 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: a16c0d1d852cb58e3dc969aa4f52a1bb7f5660dc
samples: 50
max-ns: 1000000
p99-ns: 1000000
histogram-artifact: artifacts/rt/qemu-virt-rt-check.txt
```

```rt-budget
class: timer expiry error, 5000000 ns interval
command: make check-rt (guest: timer-jitter 50 60)
config-hash: sha256:16bcbe77b4638664c34e855848a6cd21f8b2185b21b48b49987387e1cb5b2cb3
target: qemu-system-riscv64 11.0.1 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: a16c0d1d852cb58e3dc969aa4f52a1bb7f5660dc
samples: 50
max-ns: 1000000
p99-ns: 1000000
histogram-artifact: artifacts/rt/qemu-virt-rt-check.txt
```

```rt-budget
class: timer expiry error, 10000000 ns interval
command: make check-rt (guest: timer-jitter 50 60)
config-hash: sha256:16bcbe77b4638664c34e855848a6cd21f8b2185b21b48b49987387e1cb5b2cb3
target: qemu-system-riscv64 11.0.1 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: a16c0d1d852cb58e3dc969aa4f52a1bb7f5660dc
samples: 50
max-ns: 2000000
p99-ns: 2000000
histogram-artifact: artifacts/rt/qemu-virt-rt-check.txt
```

### Timer tick model: one-shot expiry and the residual periodic tick

The RISC-V per-hart timer is a one-shot comparator (a stimecmp write when
the device tree lists Sstc on every hart, otherwise the sbi_set_timer call,
which firmware turns into its own comparator write).
On every reprogram the boot CPU computes the next timer-wheel deadline
(timer_next_deadline) and trims the next interrupt down to it when it falls
within one tick period, so a sleep, receive timeout, or absolute timer fires at
its deadline rather than being rounded up to the next periodic tick
(arch_timer_program_next in arch/riscv/cpu-misc.c). The trim only shortens: an
overdue deadline, or one deferred because this CPU is mid-kernel-call, falls back
to the next full period by design, which is what avoids the near-zero-delta
reprogram livelock the code documents; and an interval timer whose period is
below one tick is floored at one tick when it rearms (timer-core.c). clock_handler
runs in dynamic-tick billing mode (timer_scale == -9): it bills the interval that
actually elapsed from arch_timer_now_ns, not a fixed increment, so a variable or
shortened interval keeps the running time charge correct.

A residual periodic tick of one nsec_inc period (the configured clock resolution,
empirically about 1 ms here) still fires even when the CPU is idle, so the system
is not tickless-idle. That tick is owned by consumers that are checked or advanced
per tick rather than off the timer wheel: round-robin timeslice accounting; the
boot-CPU time base, since clock_handler publishes qtp->nsec each tick and snap_time
reads that field rather than arch_timer_now_ns; the sporadic-server
replenishment deadline (ss_replenish_time), a sorted list checked from the
scheduler and clock path, not a wheel timer; and the stall-detector heartbeat
and its per-tick threshold check. The residual
tick's worst-case contribution to a non-timer-driven preemption is one tick period;
timer expiry itself does not pay it because the trim above programs the exact
deadline.

Before and after, reference-host CPUS=8, one-shot trim on versus off (built with the trim
disabled). The trim is load-bearing: with it removed, expiry quantizes to the
periodic tick.

| interval | trim on max | trim off max | trim on avg | trim off avg |
| --- | --- | --- | --- | --- |
| 500 us | 55 us | 1256 us | 39 us | 655 us |
| 1 ms | 66 us | 1306 us | 39 us | 650 us |
| 5 ms | 36 us | 1034 us | 28 us | 506 us |
| 10 ms | 68 us | 1133 us | 38 us | 563 us |

The trim-off average deviation lands near half the tick and the max near a full
tick, which supports a residual period of about 1 ms in this run. The 100 us and
250 us intervals are omitted here because the guest measurement loop plus TCG
emulation cannot service a wake faster than roughly 700 us to 1 ms, so both
variants read the same swamped value at those intervals and neither reflects the
timer path. The timer-jitter check in make check-rt is the regression this pins:
removing the one-shot trim pushes the 500 us row max from about 55 us to about
1256 us, past any sub-tick expiry threshold.

Full tickless-idle (extending the idle interrupt past one tick to the next real
deadline) requires a composite next-deadline over every per-tick consumer above,
not just the wheel. clock_next_deadline (kernel/time/clock-core.c) computes that
minimum across four owners in the shared arch_timer_now_ns monotonic base: the
timer-wheel deadline (timer_next_deadline), the running RR/OTHER thread's
remaining-timeslice expiry, sporadic-server replenishment (ss_replenish_time),
and the stall-detector heartbeat window (stall_next_deadline). It is read-only and
allocation-free so the idle path and the clock ISR can both call it. Skipping
ticks to only the wheel deadline would otherwise delay a sporadic-server
replenishment or miss an RR preemption; the composite minimum keeps each owner's
wakeup intact.

cpu_idle now sleeps to that composite deadline. The idle reprogram path
(arch_timer_program_next with idle set, arch/riscv/cpu-misc.c) calls
clock_next_deadline for the sleeping hart and arms the STIMER at the returned
deadline, capped at IDLE_MAX_SLEEP_NS (50 ms). The cap is a liveness backstop.
Going fully dark (masking SIE_STIE and waiting only on a cross-hart IPI) was
tried first and is unsafe: a thread migrated or readied onto a quiet hart can
lose that single IPI wakeup under a rare SMP race and hang, because the periodic
tick that used to rescue it is gone. A pin-to-CPU1 probe reproduced the hang
about two runs in three at CPUS=8; capping the sleep fixed it in five of five.
The composite deadline still shortens the sleep whenever an owner needs an
earlier wakeup, and normal wakeups arrive immediately by IPI, so the cap only
bounds the pathological miss: a quiet hart drops from the nsec_inc rate to about
1e9 / IDLE_MAX_SLEEP_NS (20 per second) rather than to zero, and a lost wakeup is
recovered within 50 ms. The idle thread itself is SCHED_RR at priority 0 and
always running on a quiet hart, so clock_next_deadline excludes it from the RR
owner; otherwise its timeslice would rearm a tick every quiet slice.

The instrumented clock handler (CONFIG_INSTRUMENTATION) logs per-hart STIMER
counts once per report second as [tickless] lines, alongside the owner/delta
[deadline] lines. The tickless-idle qemu-regress mode boots with no runnable
user work, sleeps through a quiet window, then arms one-shot sleeps and checks
each still wakes within budget; its oracle fails if any hart takes 500 or more
STIMER interrupts in a report window (a spin or a lost tickless transition) and
requires at least one hart below 100. On CPUS=4 and reference-host CPUS=8 quiet harts sit
near 20 per report second (the cap) versus the nominal 1000, while the one-shot
deadlines stay within a 20 ms lateness budget (about 10 ms max observed on TCG).
Safe software-time publication across a skipped qtp->nsec increment (a snap_time
reader depends on it) is handled by moving the clock read onto arch_timer_now_ns
rather than by adding a publication deadline here.

snap_time (kernel/time/clock-core.c) and the SNAP_TIME_INLINE macro
(kernel/include/core/macros.h) now read arch_timer_now_ns, the free-running
cycle counter, instead of the published qtimeptr->nsec. Under tickless idle the
boot CPU republishes qtp->nsec only when it wakes, so a thread reading
CLOCK_MONOTONIC while the boot CPU is idle would otherwise see time frozen across
the skipped-tick gap. Both the clock_gettime path and the timer-base timestamps
move together so relative sleeps stay consistent: the timer wheel fires against
the qtp->nsec that clock_handler refreshes to the same cycle-counter value at
each tick. The monotonic-time qemu-regress mode busy-reads CLOCK_MONOTONIC and
asserts it never steps backward and never repeats the same value for a long run
(a frozen clock would), then sleeps a second and confirms the elapsed time
reflects the gap. A pin-to-CPU1 reproducer confirmed the pre-fix read freezes on a non-boot hart.

QTIME_FLAG_TICKLESS (internal/include/sys/syspage.h) is set on idle reprograms
and cleared otherwise, marking the reprogram context the idle sleep path reads.

```rt-budget
class: timer expiry error, one-shot trim on, 500000 ns interval
command: CPUS=8 scripts/qemu-regress.sh --mode rt-check --timeout 300 --keep-logs (guest: timer-jitter 50 60)
config-hash: unknown
target: qemu-system-riscv64 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: OpenSBI QEMU bundled default (-bios default)
kernel-git-sha: 6aef5d27
samples: 50
max-ns: 55300
p99-ns: 55300
histogram-artifact: /home/jserv/rtmux-loop/build/lkl-logs/rt-check-1.log (trim on)
```

```rt-budget
class: timer expiry error, one-shot trim off, 500000 ns interval
command: CPUS=8 scripts/qemu-regress.sh --mode rt-check --timeout 300 --keep-logs (guest: timer-jitter 50 60), built with the arch_timer_program_next trim disabled
config-hash: unknown
target: qemu-system-riscv64 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: OpenSBI QEMU bundled default (-bios default)
kernel-git-sha: 6aef5d27+trim-disabled
samples: 50
max-ns: 1256100
p99-ns: 1254400
histogram-artifact: /home/jserv/rtmux-loop/build/lkl-logs/rt-check-1.log (trim off)
```

```rt-budget
class: proc cache purge
command: make check-rt (cache purge paths covered by boot/spawn pressure smoke)
config-hash: unknown
target: qemu-system-riscv64 virt
platform: qemu-only PB-TIMER-RDTIME, PB-TLB-SFENCE
opensbi: unknown
kernel-git-sha: unknown
samples: 0
max-ns: 0
p99-ns: 0
histogram-artifact: artifacts/rt/proc-cache-purge.txt
```

The NVMe IST drain-before-unmask row below is now a measured block. The driver
previously ran its completion path in polling mode: the interrupt service thread
was never spawned and a stale comment warned that the interrupt path could lose
the first post-attach completion and wedge the /usr mount. That race was closed in
the kernel (interrupt_attach_thread unmasks the PLIC source before the runmask
retarget, so the IST sees its first IRQ, and ksys_interrupt_wait latches a pending
IRQ), so dev-nvme now spawns the IST and serves completions through it. It boots in
interrupt mode and mounts /usr cleanly across 23 of 23 runs (8 local, 15 reference-host
CPUS=4).

With that path live, the span from the IST returning out of interrupt_wait, through
draining both completion queues and re-unmasking the vector, is the IST
drain-before-unmask latency. A measurement build (CONFIG_MEASURE_IST_DRAIN) times it
per completion into a log2-ns histogram. The romfs server caches its reads in a
32-block buffer cache, so the rt-latency/ist-drain-load probe reads a /usr file
larger than that cache repeatedly to evict and re-fetch every block from the device,
which the EMU_ROMFS_TESTS image supplies. Validated on the reference host (CPUS=2): the drain sits
in the 64 to 128 us band for about 95 percent of completions, with a p99 near 128 us
and a rare tail to 642 us. These are TCG emulation costs, not hardware latency (real
drain of one CQE plus a doorbell and unmask is sub-microsecond), so no budget-ns
ceiling is asserted; the measured artifact replaces the former prose.

```rt-budget
class: NVMe IST drain-before-unmask
command: EMU_ROMFS_TESTS=1 CONFIG_MEASURE_IST_DRAIN=y CPUS=2 scripts/emu.sh rtmux.run=ist-drain
config-hash: sha256:ffde302842cea1f7277b37074d19ed0a1804936835469c2ccb2928e23c80eac3
target: qemu-system-riscv64 8.2.2 virt, 2 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-INTC-PLIC, PB-DMA-COHERENT, PB-MMIO-ORDER
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 670ee6d7c2a77e1bad0a03b81df5ea6c1dc6e4db
samples: 284672
max-ns: 642500
p99-ns: 131072
histogram-artifact: artifacts/rt/nvme-ist-drain.txt
```

### Kernel non-preemptible (interrupt-disabled) windows

A kspinlock disables supervisor interrupts (SIE) while held, so while one is held
this CPU cannot take a timer interrupt and cannot preempt. The span from the
outermost kspinlock acquire (per-CPU depth 0 to 1) to the outermost release
(1 to 0) is therefore one non-preemptible, interrupt-disabled window, and unlike
an in-kernel-call span it cannot cross a context switch, since a thread never
blocks or is preempted while holding a spinlock. A CONFIG_INSTRUMENTATION build
times each such window per CPU with the RISC-V time counter, tags it with the
class of the outermost lock, and every second prints a per-CPU line with the
sample count, the worst window, and a log2-bucketed p99. The measurement vehicle
is scripts/qemu-regress.sh --mode rt-check-instr; production builds carry none of
this.

Finding (reference-host, CPUS=8, three rt-check-instr runs, per-CPU maxima): the longest
interrupt-disabled windows are consistently owned by LOCK_CLASS_MEMPART (the heap
allocator's alloc_slock) and LOCK_CLASS_SCHED (the per-CPU ready queue), with
MEMPART owning the single largest window on the busiest harts. LOCK_CLASS_TURNSTILE
(sync-chain and priority-inheritance walks) and the interrupt-path classes
LOCK_CLASS_TIMER and LOCK_CLASS_INTREVENT show smaller maxima, so first-stage IRQ
work is not the non-preemptible bottleneck. The heap allocator is the owner of the
worst window.

The unbounded part of the MEMPART window is the free-list walk. alloc_slock brackets
the two address-ordered first-fit walks in _sreallocfunc (kernel/object/alloc.c),
the constant-time list splice and coalesce, and, on a realloc that relocates, the
memcpy of the old contents; the parts that grow with state are the two walks (the
realloc-and-free insertion-and-coalesce walk and the allocation fit search, growing
with free-list length) and the relocation copy (growing with allocation size). The
lock is not held across a heap grow: the allocator drops alloc_slock before the
vm_ops->mmap callback and re-takes it only to splice the leftover page remainder
onto the free list, so page mapping is outside the non-preemptible window. The walk
length is bounded by the free-list length, which coalescing keeps to the count of
non-adjacent free regions: a fragmentation bound, not a design constant.

Measured (reference-host, CPUS=8, rt-check-instr, per-hart lines): the p99 is 3.2 us on
every one of the eight harts, and per-hart maxima run from 173.9 us to 12.66 ms.
Resolution caveat: the window is now timed with the time CSR, whose QEMU virt
base is 10 MHz, so samples quantize to 100 ns and the shortest windows land in
one or two log2 buckets. The p99 above is many ticks wide and unaffected; a
future claim about the *shortest* windows would need a finer counter.
The max owner is LOCK_CLASS_MEMPART on six harts, LOCK_CLASS_SCHED and
LOCK_CLASS_TIMER on one each, which is the attribution above.

These supersede an earlier reading of "tens or hundreds of milliseconds" max and
low-millisecond p99. That reading was an artifact of the same counter bug the
priority-inheritance boost-span section documents: irqoff_open/irqoff_close timed
with clock_cycles() (the CYCLE counter) and nonpreempt_report() scaled by
qtime->cycles_per_sec (the TIME counter's rate), inflating every window by about
300 on the reference host. Both now use cpu_clock_ticks().

Scope and honesty: the p99 is stable across harts and runs and is a real
nanosecond figure, but the max is not a latency budget. rdtime advances with
wall-clock, so a vCPU thread descheduled by the host mid-window produces a
genuinely long measured window that says nothing about the guest's lock hold time;
the 12.66 ms outlier is that, not allocator work. What survives that noise is the
class attribution, the relative ranking, and the p99, which are stable across
harts and runs. A hardware absolute still needs the FU740 run, and no QEMU
surrogate row is asserted here. A
clean absolute non-preemptible-window budget shares the real-hardware measurement
gate with the physical-board GPIO fixture. This slice measures the lock-held
duration only: it excludes the acquire spin (interrupt_lock disables SIE before
spinning, near zero under this workload), raw interrupt_disable / INTR_LOCK spans
that do not go through a kspinlock, and preemption-disabled-only spans that keep
SIE on. Use
`scripts/fu740-irqoff-budget.sh --budget-ns N --runner '<instrumented board command>'`
for the FU740 run; the runner must boot the `rt-check-instr` configuration and
append `irqoff-board: ... FU740 ...` and `irqoff-timer: ...` metadata to the
serial log.
`make check-fu740-smoke-scripts` also checks the irqoff parser with a synthetic
MEMPART row; it is a script-regression gate, not an absolute hardware budget.

Attribution check: every eighth report one hart, in turn, also prints `irqclass:` lines
for its three highest lock classes (spans, class maximum, class p99 bucket; more lines
would themselves delay the critical task, since each is printed with interrupts off), and `irqoff:`
carries `p99_class`, the class with the highest p99. One `check-rt-instr` run on four harts under QEMU (one run, so
an observation; the maxima include host descheduling) gave, per hart, MEMPART a p99 of
12.8 us and a maximum of 0.53 to 0.66 ms, never the maximum owner. The highest p99
belonged to SOUL (the object freelists; 51 to 205 us) and TURNSTILE (26 to 51 us); the
maxima to INTREVENT (up to 38 ms on hart 0, a host stall), PROCVEC, CHANNEL and THREAD.
The paragraph above, that MEMPART owns the worst window, did not reproduce on this
configuration; repeat before building on either reading.

Closing the worst owner: the free-list walk is deliberately not split to drop and
reacquire alloc_slock mid-walk. The walk builds the interior prev, pp, and fit
pointers that the later insertion and coalesce steps consume; dropping the lock
lets another hart mutate the list and invalidate them, so a correct version would
have to restart from the head after every reacquire, risking an O(n squared)
rescan or livelock under allocator churn. A segregated-bin or slab-per-size
allocator would give a constant walk bound but is a full allocator replacement,
unwarranted for a single-heap microkernel whose realtime wake and dispatch paths
are already allocation-free by construction (the reserved-capacity notification
path). So the worst owner is left as measured. The durable evidence is the class
attribution above, and a hard absolute max or p99 budget for this window shares the
real-hardware measurement gate with the physical-board GPIO fixture: the QEMU-TCG
absolute values (hundreds of milliseconds max, low-millisecond p99) are emulation
timing noise, with the max spikes attributable to host vCPU descheduling. They are
not a real-hardware figure and not a defensible budget.

Nested-interrupt policy: RTMux does not nest interrupts inside a kspinlock window.
kspinlock_lock leaves SIE off for the whole held span, and first-stage IRQ handlers
that take a lock use kspinlock_lock_irqsave, which keeps SIE off, so a
higher-priority IRQ does not preempt a lower first-stage handler mid-window. The
interrupt-disabled window is therefore bounded by the lock-held duration measured
here, not by interrupt nesting.

Preemption model completeness: there is no separate preemption-disabled-only
window class to measure. The preempt_disable / preempt_enable primitive
(kernel/include/lock.h) and its pc_preempt_count are defined but have zero callers
and zero readers tree-wide, so they never fence anything and no code observes the
count; the older "function-level preempt_disable" comments describe the
in-kernel-call fence, not that dead primitive. A kernel call defers the clock's
preemption while in_kernel_context() holds, but long kernel loops (the xfer copy,
the connect and channel namespace walks, sync) cooperatively yield at
NEED_PREEMPT / KSYS_PREEMPT / KEXT_PREEMPT checkpoints that KCALL_RESTART to
dispatch, so the non-preemptible span between checkpoints is bounded by the loop
chunk rather than by the whole call. The measured kspinlock windows are the worst
class for interrupt latency because interrupts are fully off; the remaining
scheduler-preemption delay is cooperative, bounded either by an explicit restart
checkpoint in a long loop or by normal kcall return where no checkpoint exists.
An interrupt-enabled kcall chunk can be longer than a spinlock hold, but it is
less severe because interrupts still run and set pc_pending_preempt_prio for the
next checkpoint.

Preemption-checkpoint inventory gate: the argument above only holds if every
long or unbounded loop in the scheduling-critical subsystems (kernel/ipc, sync,
xfer, thread, ext, sched, time) really is one of the three benign shapes, so
scripts/preempt-inventory.sh audits that no unclassified loop slips in.
It skips the trivially bounded counting loops (an integer-induction for, a
NULL-terminated list walk, a while with its own decrement) and requires every
other candidate loop to be listed in scripts/preempt-inventory.txt as one of:
bounded (a real finite runtime bound, such as an iov part countdown, a
priority-ordered chain of fixed depth, or a cross-hart handshake bounded by the
peer clearing its wait state), checkpointed (a KSYS_PREEMPT / KEXT_PREEMPT
drain that restarts when a higher-priority thread is runnable), or irqoff (a
window under a named kspinlock, or a watchdog-capped cross-hart quiescence spin,
that is a measured non-preemptible span rather than a scheduler-preemption
delay). The inventory is keyed on the file and the normalized loop text and
matched as a multiset, so it survives reindentation and line moves; editing a
loop or adding a new one makes it show up as unclassified until it is
reviewed and recorded. The gate is pure static text analysis, so it runs in the
default make check next to check-lock-rank. Check: make check-preempt-inventory.
The current tree classifies 141 loops (73 bounded, 9 checkpointed, 59 irqoff).

### Stop-request lock hold

On each of three four-hart QEMU boots, a process issued 32
`ONE_THREAD_HOLD` / `ONE_THREAD_CONT` pairs to a peer that waited on a
semaphore for release. Every request succeeded and each peer joined.
A diagnostic build recorded the existing outermost `irqoff_open` and
`irqoff_close` timestamp difference for the tagged acquisitions in
`thread_stop_request`. The tag is inside the interval. The diagnostic
logged after unlock, which is also where an optional reschedule IPI is
sent. The probe did not record IPI delivery.

| Boot | 1-tick difference | 2-tick difference |
| --- | ---: | ---: |
| 1 | 14 | 18 |
| 2 | 19 | 13 |
| 3 | 11 | 21 |

The largest observed difference was two ticks on a 10 MHz guest clock.
Quantization permits an interval approaching 0.3 µs for that reading.
Acquisition spin occurs before the opening timestamp. The workload
did not exercise deliberate contention or measure spin time, so these
figures do not bound total interrupts-off latency.

A local evidence directory, not in the tree, contains
the diagnostic diff (`instr.patch`), guest source (`hold.c`), runner
(`run.py`), binary hashes and serial logs. An initial guest binary exited
with status 139 before recording a sample. The table uses the three
subsequent boots of the rebuilt binary (`native-1.log` through `native-3.log`).

```perf-evidence
claim: all 96 tagged requests produced a timestamp difference of one or two guest ticks
metric: outermost stop-request lock interval measured by the existing irqoff hooks, excluding acquisition spin
command: from the evidence directory, python3 run.py rerun.log boots the instrumented image on host CPUs 4–7 and executes stop-hold
config: build 6 with instr.patch, CONFIG_INSTRUMENTATION=y, guest roottask built with instr.patch, CPUS=4 EMU_ICOUNT=1, RV64 single-thread TCG
baseline: stop_one_thread on build 6 published the request without taking thread_stop_slock
result: 44 one-tick and 52 two-tick differences, zero failed requests in the three measured boots
rollback-threshold: no absolute hardware threshold specified for this hold
```

### Teardown span against the process table

Two teardown phases used to walk a global table. Destroying a capability-gated
global channel revoked its gating cap by scanning the endpoint cap table of every
process in `process_vector`, and a thread exit in a process that had attached an
interrupt scanned all of `interrupt_vector` for that process's entries. Both run
in a kernel-call body, which nothing preempts, so their length was a
non-preemptible span that grew with every process (or interrupt) in the system.

Now a gated channel keeps a holder record (`global_channel_t.gate_holders`,
under the leaf `channel_gate_slock`): the creator's pid, then the pid of every
process a native cap transfer installs the gating cap in. The gating cap carries
its channel's directory index in its context, so the transfer finds the channel
in O(1) and checks the directory still holds it before touching it. Destroy
closes the record and revokes in the recorded tables only; a transfer that lands
after the close revokes its own copy. More than eight distinct live holders set an
overflow bit, and only then does destroy fall back to the full walk; each record
that overflows is counted in `/sys/kstats` `channel.gate_overflows`. Interrupt
entries sit on their owner's `process_t.interrupts` list (under its `vec_slock`),
and thread teardown releases from that list (`interrupt_detach_owned`).

The span is measured by the kernel itself under `CONFIG_INSTRUMENTATION`
(`teardown_span_begin`/`_end` around both phases, read through
`RTMUX_TCTL_TEARDOWN_SPAN`) and gated by `/bin/teardown-span` in the rt-check
sequence: it times one gated-channel destroy per sample with the boot process set
alive, fills the process table to 512 with idle residents, and times it again. Each
fill runs a 200 ms warm-up and then five rounds of 31 samples; the gate compares
the lowest round median at each fill and fails above 1.2. The warm-up and the
rounds are there because under QEMU a vCPU that has just idled runs this
microsecond-scale path about twice as slow, and a whole round can land on such a
stretch: one boot read 2.3 us for every round at 10 processes and 2.3, 4.1, 4.0,
2.4 and 2.3 us at 512. On a kernel without the counters the probe prints SKIP, so
`make check-rt` carries it at no cost; `make check-rt-instr` runs it (the
mode raises the guest to 1280 MiB, since a resident takes about 2 MiB) and writes
the blocks below next to its log through `scripts/rt-trace-budget.py
--teardown-log`, which judges the probe's verdict line again: it refuses a limit
other than 1.2, a ratio the two medians do not give, or one over 1.2, so a
probe that loosened its own limit yields no blocks. The CI leg is experimental:
it is a timing ratio on a shared runner.

Measured (local host shared with other guests, rt-check-instr, CPUS=8 unless
noted):

- Before, the walk forced on (the same code path as the old revoke): 7.3 us at 8
  processes, 624.5 us at 512, ratio 85.5. On the unmodified tree, with single-round
  sampling, 9.1 us against 977.5 us (ratio 107).
- After: 2.3 us at 8 processes against 2.5 us at 512 (ratio 1.086) on a probe-only
  boot; in the full rt-check-instr sequence, which then passes, 2.3 us against
  2.3 us (ratio 1.000) at 10 against 512, and 2.0 us against 2.1 us (ratio 1.050)
  at 11 against 512 on the final tree with `make check-rt-instr` at its default
  single hart (the blocks below).

```perf-evidence
claim: destroying a gated global channel no longer costs a revoke scan per process in the system
metric: lowest round median of the kernel-timed gated-channel revoke span (teardown_span), boot set against 512 processes
command: CPUS=8 scripts/qemu-regress.sh --mode rt-check-instr --timeout 900 --keep-logs (teardown-span lines)
config: local host shared with other guests, CPUS=8, QEMU 8.2.2 TCG virt 1280 MiB, bundled OpenSBI, CONFIG_INSTRUMENTATION=y
baseline: 7300 ns at 8 processes, 624500 ns at 512 (ratio 85.5) with the every-process walk
result: 2300 ns at 8 processes, 2500 ns at 512 (ratio 1.086); in the full sequence 2300 ns at 10 against 2300 ns (ratio 1.000), and 2000 ns at 11 against 2100 ns (ratio 1.050) at CPUS=1
rollback-threshold: a ratio above 1.2 between the boot set and 512 processes on a warmed, quiet round withdraws the claim
```

These are QEMU figures and the platform field says so. The interrupt-off budget
on hardware for this phase is the Unmatched run through
`scripts/fu740-irqoff-budget.sh`, which boots the same rt-check-instr sequence; it
has not been run, so no hardware figure or `budget-ns` is asserted here. A gated
channel handed to more than eight live processes still pays the full walk at
destroy. The interrupt-release phase has its own statistics set and its own
case in the probe, below.

```rt-budget
class: teardown span, gated-channel revoke, 11 processes
command: make check-rt-instr (scripts/qemu-regress.sh --mode rt-check-instr --timeout 900 --keep-logs)
config-hash: sha256:5a2ad9f08659cd0521ce73b58695bc6e8e6eef019130f08c6b532c8c994466c8
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 1280M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fa3f1b plus this change
samples: 31
max-ns: 2400
p99-ns: 2300
histogram-artifact: build/lkl-logs/rt-check-instr-1.log.rt-budget.md
```

```rt-budget
class: teardown span, gated-channel revoke, 512 processes
command: make check-rt-instr (scripts/qemu-regress.sh --mode rt-check-instr --timeout 900 --keep-logs)
config-hash: sha256:5a2ad9f08659cd0521ce73b58695bc6e8e6eef019130f08c6b532c8c994466c8
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 1280M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fa3f1b plus this change
samples: 31
max-ns: 2200
p99-ns: 2200
histogram-artifact: build/lkl-logs/rt-check-instr-1.log.rt-budget.md
```

#### Interrupt release against the system's attachments

`RTMUX_TCTL_TEARDOWN_SPAN` keeps one statistics set per phase, chosen by the
`phase` field of `struct _teardown_span_stats` (`_TEARDOWN_SPAN_GATE_REVOKE`,
`_TEARDOWN_SPAN_INTR_RELEASE`; an unknown phase is `EINVAL`), so a run of one
phase no longer moves the other's count, sum, max or last. The interrupt-release
span is the `interrupt_detach_owned` call of a thread exit in a process that has
attached an interrupt.

The probe's `interrupt_release_scale` case times a thread that attaches to one
PLIC source and exits, as a sample, first with the boot set of attachments and
then with a holder process keeping 256 more live. It takes sources from the
QEMU `virt` device tree: virtio-mmio sit at 1-8, the UART at 10, the RTC at 11
and PCIe INTx at 32-35, with `riscv,ndev` 95. Raw sources 36-43 are driven by no
device and no in-tree user (the other IRQ fixtures use 20), and every attachment
is `NO_UNMASK`, so none can fire. Eight sources can be shared, so the holder
takes the full 32 per source (`INTR_LEVEL_ATTACH_MAX`) for 256 attachments; the
timed thread uses source 44, because a full level admits no further attachment.
The timed thread's own process holds one entry and the 256 sit on the holder's
list, so only a release that walks the system's attachments, not its own, gets
slower. `/bin/teardown-span` holds `RTMUX_PRIV_CAP_IRQ` in the boot manifest for
this, which also covers its idle residents, being copies of the same image.

A thread exit takes 13 to 30 us here, with outliers past 50 us, well above the gated-channel revoke,
because the release ends with `intrevent_flush`, which waits for the other
harts; its samples are therefore spread widely and a round median can move by a
third between rounds. The gate compares the lowest round median at each fill and
fails above 2.0 (`IRQ_RATIO_LIMIT_X1000`). The ratio over seven boots with
`CPUS=4` (QEMU 11.0.2, 1280 MiB, bundled OpenSBI, the 256 held against none) was
0.904, 0.983, 0.994, 1.021, 1.241, 1.248 and 1.362. As a negative control, a
test-only walk of all of `interrupt_vector` at the top of
`interrupt_detach_owned` (removed again) gave 23.6 us at no extra attachments
against 70.6 us with 256, a ratio of 2.99, and the gate failed. The bound sits
between the two, about 1.5 times above the highest passing ratio and 1.5 times
below the failing one; at a limit of 1.2 three of the seven passing boots
would have failed.

`make check-rt-instr` runs the case with the rest of the probe;
`scripts/rt-trace-budget.py --teardown-log` judges its verdict line again (the
fill, the limit, the ratio and the medians against the rows) and
`scripts/qemu-regress.sh` refuses a log with no such verdict, so the phase
cannot go unexercised. The lane is experimental like the revoke gate.

```rt-budget
class: teardown span, interrupt release, 0 system attachments
command: scripts/qemu-regress.sh --mode rt-check-instr --timeout 900 --keep-logs
config-hash: sha256:6ad5a5d88554b8af9ca10522ef762e1c0dd4eeca2f552afe5a381f25f80abff9
target: qemu-system-riscv64 11.0.2 virt, 4 vCPU, 1280M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 6485811a plus this change
samples: 31
max-ns: 53600
p99-ns: 29600
histogram-artifact: build/lkl-logs/rt-check-instr-1.log.rt-budget.md
```

```rt-budget
class: teardown span, interrupt release, 256 system attachments
command: scripts/qemu-regress.sh --mode rt-check-instr --timeout 900 --keep-logs
config-hash: sha256:6ad5a5d88554b8af9ca10522ef762e1c0dd4eeca2f552afe5a381f25f80abff9
target: qemu-system-riscv64 11.0.2 virt, 4 vCPU, 1280M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 6485811a plus this change
samples: 31
max-ns: 24600
p99-ns: 21600
histogram-artifact: build/lkl-logs/rt-check-instr-1.log.rt-budget.md
```

### Page-table holds per 2 MiB region

Roottask changes a process's page tables through `__KSYS_PRIV_MANIPULATE`,
which holds the global `as_slock` with interrupts off. A call used to cover the
whole range it was given, so a 64 MiB mmap was one hold for the whole walk.
Roottask now issues one call per 2 MiB region (`PTE_OP_PREEMPT` in
`servers/roottask/mem/mm-pte.c`) and the kernel refuses a call that crosses one
(`kernel/ext/manipulate.c`), so one hold covers at most 512 leaf entries. The
page tables a call needs are counted under the lock, allocated with it dropped,
and installed under it. A count that requires allocation has its own timed
hold, charged to the operation that requested the tables. PREALLOC also has
a separate operation counter, which no mapping reaches today: `setup_mappings`
(`servers/roottask/mem/as/mmap.c`) calls `pte_prealloc` only for the part of
an entry past the bytes it preloads, and its one caller preloads the whole
mapping, as there is no demand paging. The instrumented rt-check run reads
`explicit_prealloc_calls=0` after `pte-span`'s five locked 64 MiB rounds. Outside a load, a successful MAP into empty
user slots takes a local fence. Changes to valid entries in that address
space flush the harts running it before the call returns.

A shared file mapping adds three calls to this: `PTE_OP_CLEAN`, `PTE_OP_PEEK`
and the unmap with `PTE_OP_TRACK`, which read the dirty bits of at most 64 pages
per call, cut at 2 MiB boundaries, under the same hold. `PEEK` changes no entry
and flushes nothing; the other two flush as a `PROT` does. The
first store to a clean page of such a mapping also takes one store page fault
on a hart that leaves the dirty bit to software (Svade): the handler sets it
and returns without a lock (`user_fault_stale` in `arch/riscv/trap-handler.c`).
A hart that sets the bit itself (Svadu) takes no fault. Under Svade a thread
that must not take the fault stores to its pages once before its deadline-bound
work starts, or maps the file without `MAP_SHARED` write access.

The system-wide span counts these calls under their own kinds: `PTE_OP_CLEAN`
and `PTE_OP_PEEK` each have a counter and a longest hold, and a tracked unmap
counts under the unmap kind and in the range probe's unmap coverage. Each is at
most 64 pages, so the 2 MiB check covers them too. The 64 MiB probe maps no
file, so these calls are not part of its wake measurement; the msync cases of
`/bin/pte-partial` run them, and on an instrumented kernel print their counts
and longest holds (the `pte-partial page-table holds` line). One four-hart QEMU
boot on a loaded host, over the msync group (11,846 page-table calls, none over
2 MiB), counted 169 clean calls with a longest hold of 361.0 microseconds, 142
peek calls with 131.5 microseconds, and 3,953 unmaps, tracked ones included,
with 53.2 microseconds. These are TCG figures from one boot and no budget is
asserted. The snapshots
(`RTMUX_TCTL_PTE_SPAN` and `RTMUX_TCTL_PTE_RANGE`) take `as_slock` themselves
and their holds are not recorded either. A call that fails to reserve tables
notes its failure after it takes the lock again, so a snapshot taken between
the failure and that note can still see a run as complete. The probe assumes the armed range is touched
only by the workload under test: a call that completed before the arm, or one
refused before it reached the lock (a missing `PTE_OP_PREEMPT`, a range across
a 2 MiB boundary), is not seen and leaves a complete run standing. A call that
began before the arm and takes the lock after it ends the run of its kind.

In the instrumented rt-check suite, `/bin/pte-span` maps, locks, touches
and unmaps five distinct 64 MiB ranges. For each round,
`RTMUX_TCTL_PTE_RANGE` records contiguous MAP and UNMAP coverage in the
process address space, the largest call, and table-reservation holds.
The global `RTMUX_TCTL_PTE_SPAN` sample also checks the system-wide 2 MiB
call limit. A higher-priority FIFO thread sleeps against absolute 1 ms
deadlines. At least one wake over the rounds must have userspace clock reads
that fall within the measured MAP span, which shows that the waker ran during
a mapping; one round alone need not, since a mapping can be over inside one
period of the waker (a CI run had two of five rounds with none, at a lateness
of 0.5 ms). These reads do not show that a timer was pending at the
deadline, since a sleep submitted late returns at once. The queued-timer
trace below checks that separately. The maximum lateness over intervals
overlapping the MAP syscall must stay within 30 ms. The guest reports
SKIP on a kernel without instrumentation. The runner requires the final
invocation's scoped rounds, totals and PASS. The standalone exporter
also reads historical combined MAP/UNMAP reports under their original
classes.

The waker is not pinned, and pinning the probe would not place the holds:
roottask issues the calls from its own threads. On more than one hart the waker
can run on another hart than the one in a hold, so the lateness is a figure for
the whole guest and bounds nothing about the delay on the holding hart. The
per-hold maxima are the measurement of that.

TLB maintenance after a call is already as narrow as correctness allows
(`kext_pte_manipulate`, `kernel/ext/manipulate.c`). It runs after `as_slock`
is released. A MAP that only filled empty slots (no `SV39_CHANGED_VALID`) needs
this hart's `sfence.vma` and no IPI; any change that removes or replaces a
translation flushes only the harts whose `satp` holds the address space
(`cpu_tlb_flush_adp`), since a hart in another address space holds none of its
entries (`as_switch` flushes). An UNMAP or a MAP over a valid entry cannot skip
that flush even when it frees no page, because a stale entry would still map the
old frame. A change to an address space being loaded defers the flush to the
start of the process only where `load_flush_deferrable` accepts it (a MAP
that fills empty slots, or a protection change); an UNMAP, a MAP over a valid
entry or a refused call still flushes every hart at once. So there is no broader flush left
to narrow, and the hold bound of 2 MiB per call is the remaining lever.

Measured with rt-check-instr at CPUS=4 on a local host running other guests
(load average 37 to 43): the longest MAP hold was 39.6 us and the longest
UNMAP hold 110.6 us over 160 calls each, every call 2 MiB at most. A second
run under heavier load (load average 47) gave 554.9 us and 61.5 us. The
waker's maximum lateness was 14.1 ms and 29.6 ms across the combined MAP
and UNMAP phases. These runs measured different host loads and do not
isolate the cause of either maximum. The historical blocks below report
QEMU TCG measurements. The hold timer starts before lock acquisition and
ends at the accounting sample before unlock, so it includes spin time and
omits the tail of the critical section. The archived fixture retained only
maxima. Each historical `p99-ns` field repeats the corresponding maximum
as an upper bound. PREALLOC recorded zero calls, and the original kernel
recorded no per-hold measurements.

The acceptance criterion is a maximum wake lateness of 30 ms during the
entire 64 MiB MAP syscall. A separate diagnostic build traced one round
on each of three four-hart boots. Each round recorded 32 MAP calls, 32
UNMAP calls and 32 table-reservation holds, covering at most 2 MiB
apiece. After the mapping workload, the
diagnostic also sampled an equal-duration idle control on the same boot.
The table counts wake intervals from deadline to observation that
overlapped the indicated measurement window.

| Boot | MAP intervals over 30 ms / observed | MAP maximum (ms) | Idle intervals over 30 ms / observed | Idle maximum (ms) |
| --- | ---: | ---: | ---: | ---: |
| 1 | 1 / 4,201 | 38.9533 | 3 / 3,029 | 98.7332 |
| 2 | 2 / 3,180 | 79.3664 | 2 / 2,935 | 43.2163 |
| 3 | 11 / 3,720 | 104.0002 | 3 / 4,246 | 61.4982 |

All three MAP runs exceeded the criterion. On boot 3, 103.7126 ms of
the worst interval elapsed between the deadline and timer expiry on hart
0. Across host reads spanning 95.42 ms of that stage, the run-queue wait
counter of that hart's QEMU thread rose by 76.19 ms. Linux can post at
dispatch a wait that began earlier, so the delta shows host contention
without apportioning the guest delay. The idle controls also exceeded
30 ms on every boot. The quiet-host measurement remains outstanding.

A second diagnostic on revision `10f6c054` recorded software timer
insertion under the timer-wheel lock and matched each sleep deadline
to expiry, READY, the user-return boundary and the userspace clock read.
Three fresh four-hart boots ran one 64 MiB MAP each. Their maximum lateness
over the whole MAP call was 4.2598, 5.6514 and 2.7295 ms across 764, 879
and 805 overlapping observations. All three met 30 ms. Within the span
from first to last MAP chunk, 3, 4 and 4 observations respectively had
a timer already queued by its deadline and all subsequent stages inside
the span. Those measurements establish that the FIFO waker ran during
the mapped workload. They do not locate a wake within a particular lock
hold. The paired idle maxima were 3.8884, 0.8884 and 2.7816 ms.

```rt-budget
class: pte span, as_slock hold of one MAP call, 64 MiB mmap
command: scripts/qemu-regress.sh --mode rt-check-instr --timeout 2400 --keep-logs
config-hash: sha256:9ac375ca5bc53ce8405e903d13f1d5dda726c15e4055006bbf641f38b1c986f5
target: qemu-system-riscv64 11.0.0 virt, 4 vCPU, 1280M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: build 1 plus this change
samples: 160
max-ns: 39600
p99-ns: 39600
histogram-artifact: build/lkl-logs/rt-check-instr-1.log.pte-span.rt-budget.md
```

```rt-budget
class: pte span, as_slock hold of one UNMAP call, 64 MiB munmap
command: scripts/qemu-regress.sh --mode rt-check-instr --timeout 2400 --keep-logs
config-hash: sha256:9ac375ca5bc53ce8405e903d13f1d5dda726c15e4055006bbf641f38b1c986f5
target: qemu-system-riscv64 11.0.0 virt, 4 vCPU, 1280M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: build 1 plus this change
samples: 160
max-ns: 110600
p99-ns: 110600
histogram-artifact: build/lkl-logs/rt-check-instr-1.log.pte-span.rt-budget.md
```

```rt-budget
class: pte span, 1 ms waker lateness over a 64 MiB mmap, munmap
command: scripts/qemu-regress.sh --mode rt-check-instr --timeout 2400 --keep-logs
config-hash: sha256:9ac375ca5bc53ce8405e903d13f1d5dda726c15e4055006bbf641f38b1c986f5
target: qemu-system-riscv64 11.0.0 virt, 4 vCPU, 1280M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: build 1 plus this change
samples: 9437
max-ns: 14103300
p99-ns: 14103300
histogram-artifact: build/lkl-logs/rt-check-instr-1.log.pte-span.rt-budget.md
```

The scoped probe in the four-hart rt-check-instr run on `10f6c054`
with the scoped measurement changes covered 320 MiB over five MAPs.
The table-reservation samples and whole-MAP wake measurements follow.

```rt-budget
class: pte span, table reserve count under as_slock
command: CPUS=4 scripts/qemu-regress.sh --mode rt-check-instr --timeout 2400 --keep-logs
config-hash: sha256:e5ed68c8be86530e33198a242ec7f41eddf64b167dea5586da0f192765e084fa
target: QEMU 11.0.0 virt, four harts, 1280 MiB, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 10f6c054 plus scoped PTE measurement
samples: 160
max-ns: 107900
p99-ns: 107900
p99-method: upper bound from the observed maximum
histogram-artifact: build/lkl-logs/rt-check-instr-1.log
```

```rt-budget
class: pte span, 1 ms FIFO waker lateness during 64 MiB mmap
command: CPUS=4 scripts/qemu-regress.sh --mode rt-check-instr --timeout 2400 --keep-logs
config-hash: sha256:e5ed68c8be86530e33198a242ec7f41eddf64b167dea5586da0f192765e084fa
target: QEMU 11.0.0 virt, four harts, 1280 MiB, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 10f6c054 plus scoped PTE measurement
samples: 5337
max-ns: 7077700
p99-ns: 7077700
p99-method: upper bound from the observed maximum
budget-ns: 30000000
histogram-artifact: build/lkl-logs/rt-check-instr-1.log
```

A MAP hold and an UNMAP hold now carry a numeric ceiling. Every hold is one
kernel call, at most 2 MiB: `pte_manipulate` (`servers/roottask/mem/mm-pte.c`)
splits each range, `PTE_OP_PREALLOC` included (`pte_prealloc` goes through it),
and `ksys_manipulate` refuses a call without `PTE_OP_PREEMPT` or across a 2 MiB
boundary before it takes `as_slock`. The tables a call needs are counted under
the lock and then filled with it dropped (`cpu_pte_reserve_fill`), so the
allocation never runs under `as_slock`; only the count and the install do. The
probe confirms it: the longest call, the longest reserve and the system-wide
longest call were all 2,097,152 bytes. The ceiling is twice the worst MAP hold
below (51.4 us, 102.8 us), the same for both rows; the UNMAP hold was 26.4 us.
The figures are QEMU TCG on a lightly loaded host (load average 1.8 to 2.8 on
64 cores); the `rt-conditions` blocks record that.

What checks the ceiling: `make check-rt-budgets` refuses a block whose maximum
exceeds its `budget-ns`, so the recorded figures stay under it. The probe does
not fail a run on a hold, because a hold here is mostly host scheduling. Older
runs on hosts running many guests (load average 37 to 47 on 64 cores) gave an
UNMAP of 110.6 us and a MAP of 554.9 us, and the table reserve rows above, a
part of one MAP hold, show 107.9 us from the same kind of host. The load rule
follows: a figure counts against the ceiling only when the host's one-minute
load average is below an eighth of its core count (8 on 64 cores). Above that
it is a host-load result, repeated on a quieter host before it is read as a
kernel regression. The load average is necessary, not sufficient: it does not
show a host vCPU being descheduled, so the ceiling is provisional until it has
been confirmed over repeated quiet runs. The `rt-instr` CI leg that takes the
measurement is experimental, so no pull request is blocked on it.

The table reserve holds are separate holds of `as_slock`: the count that
precedes each fill is timed on its own and is not part of the MAP figure, so
the MAP ceiling does not bound it. No quiet-host figure was recorded for it;
the 107.9 us above is from a loaded host, and the reserve has no ceiling until
one is. A per-512 KiB figure (a quarter of a hold) would sit below the observed
maximum and is not used.

```rt-budget
class: pte span, as_slock hold of one MAP call, ceiling
command: CPUS=4 scripts/qemu-regress.sh --mode rt-check-instr --timeout 2400 --keep-logs
config-hash: sha256:18be9e0fa0ea9f9b707a85fe2723ad64b537b2a2771edc938d0e4aba6cc2cfdf
target: qemu-system-riscv64 11.0.2 virt, 4 vCPU, 1280M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 807000ed
samples: 160
max-ns: 51400
p99-ns: 51400
p99-method: upper bound from the observed maximum
budget-ns: 102800
histogram-artifact: build/lkl-logs/rt-check-instr-1.log.pte-span.rt-budget.md
```

```rt-conditions
class: pte span, as_slock hold of one MAP call, ceiling
board: qemu-system-riscv64 11.0.2 virt, multi-threaded TCG
harts: 4
load: the pte-span probe alone in the guest; host load average 1.8 to 2.8 on 64 cores
duration: 160 MAP calls of 2 MiB (five rounds of 64 MiB)
method: kernel clock read before the as_slock acquire and at the accounting sample before the unlock of each call, so the tail of the critical section is omitted (pte_span_begin, pte_span_note in kernel/ext/manipulate.c); max over all calls
instrumentation: CONFIG_INSTRUMENTATION=y
max-ns: 51400
p99-ns: 51400
budget-ns: 102800
```

```rt-budget
class: pte span, as_slock hold of one UNMAP call, ceiling
command: CPUS=4 scripts/qemu-regress.sh --mode rt-check-instr --timeout 2400 --keep-logs
config-hash: sha256:18be9e0fa0ea9f9b707a85fe2723ad64b537b2a2771edc938d0e4aba6cc2cfdf
target: qemu-system-riscv64 11.0.2 virt, 4 vCPU, 1280M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 807000ed
samples: 160
max-ns: 26400
p99-ns: 26400
p99-method: upper bound from the observed maximum
budget-ns: 102800
histogram-artifact: build/lkl-logs/rt-check-instr-1.log.pte-span.rt-budget.md
```

```rt-conditions
class: pte span, as_slock hold of one UNMAP call, ceiling
board: qemu-system-riscv64 11.0.2 virt, multi-threaded TCG
harts: 4
load: the pte-span probe alone in the guest; host load average 1.8 to 2.8 on 64 cores
duration: 160 UNMAP calls of 2 MiB (five rounds of 64 MiB)
method: kernel clock read before the as_slock acquire and at the accounting sample before the unlock of each call, so the tail of the critical section is omitted (pte_span_begin, pte_span_note in kernel/ext/manipulate.c); max over all calls
instrumentation: CONFIG_INSTRUMENTATION=y
max-ns: 26400
p99-ns: 26400
budget-ns: 102800
```

The pending-send lend (`channel_lend_pending`, run when a message send or a
notification queues with no receiver waiting, and by a priority walk that
reaches a SEND-blocked thread) walks the channel process's thread vector
under the process's `vec_slock`, at most 32 slots per hold, until it finds a
thread that last received on the channel; for that thread it takes the
channel's lock to raise the loan against the current pending priority. The
two locks are never held together. The total work grows with the process's
thread count, but each lock hold is bounded: a 32-slot scan, or a few loads and stores under
the channel lock. As in the measurement method above, the spin to acquire
either lock, which also runs with interrupts disabled, is not part of that
bound. The message send used to make this walk with no lock held. Not
separately measured.

### Slot vector growth under the vector lock

The slot vectors (a process's threads, timers, channels and connections, and the
global `process_vector`, `global_channel_vector` and `interrupt_vector`) are
mutated under a kspinlock: `vec_slock`, `process_vector_slock`,
`global_channel_slock` or `intr_attach_slock`, each held with interrupts off.
`vector_add` (kernel/object/vector.c) used to allocate the larger slot array
with that lock held when the vector was full, so the heap allocator's free-list
walk, and a heap grow with its page mapping, ran inside the caller's
interrupts-off window.

Now no slot array is allocated under a vector's lock. `vector_add` takes a free
slot at or above the index asked for, or returns -1. The caller then drops the
lock and calls `vector_grow`, which allocates the larger array with no lock
held, takes the lock, switches the vector to it, drops the lock, and the caller
makes its add again (thread create, timer create, channel create, connect
attach, process create and interrupt attach; boot and kernel-thread callers use
`vector_add_grow`). The
work done with the lock held is bounded by the vector's size, at most
VECTOR_MAX (65534) slots: the free-list scan for a slot at or above the index,
and on a grow the copy of the old slots, the fix-up of the free list that runs
through them and the linking of the new slots. When another hart grew the
vector between the allocation and the lock, the array is freed after the lock
is dropped. A caller repeats its add only when another hart took the slot made
for it (the `vector_grow`, `vector_add_grow` and `interrupt_attach_commit`
loops are `peer_dependent` in scripts/preempt-inventory.txt; the other callers
retry with a backward goto, which that inventory does not scan). The host test
tests/host/test-kernel-vector.c fails if the allocator is called with the
vector's lock held. The souls are taken before the locks too: channel create
takes its channel from the soul pool before `chvec_lock`, and connect attach
takes its connection (and, for a channel that wants disconnect notices, the
notice reservation) before both processes' `vec_slock`, dropping the locks and
starting again when it finds it needs one it lacks. An empty pool therefore
grows through the allocator with no vector lock held; the `--attach-souls`
debug-inject stage reports the kspinlock depth at that grow (0) for both pools.
A soul taken for an attempt that then fails is returned after the locks are
dropped.

### Notification REPLACE and IF_UNIQUE walk

A notification send with REPLACE or IF_UNIQUE (`notification_add`,
kernel/ipc/notification.c) scans every send-queue entry at its priority for one
of the same code and source, with the channel lock held and so with interrupts
off. The walk has no checkpoint; its length is the entry count at that
priority. Bound: at most 256 (`CHANNEL_FOREIGN_NOTIFICATIONS_MAX`)
notifications that `msg_send_notification` queued over other processes'
connections, plus what the channel's own process sent itself, sigevent
notifications (timer and interrupt events hold one reserved entry each; a
`msg_deliver_event` notification is not counted), kernel notifications
(disconnect, unblock, signal, death notices, each bounded by its source) and
send-blocked threads at that priority. A send past the cap fails with `EAGAIN`
(see `docs/capability-abi.md`), so a client can no longer lengthen another
process's walk without limit by sending distinct values; a notification that
folds, is replaced or is dropped by IF_UNIQUE allocates nothing and is not
refused. What the cap does not cover: a process sending to its own channel,
and a server delivering distinct `SIGEV_NOTIFICATION` events with
`msg_deliver_event` over a client's connection, can each still add entries
without a per-channel limit, bounded only by notification memory and any
process limit; the bound above is not a constant for those.

Measured (QEMU virt TCG, `CPUS=4`, syscall-testing notifications suite, mean of
200 sends each, two runs): an IF_UNIQUE send of a fresh value refused at the
cap took 19271 and 23001 ns with 256 entries at its priority, against 4685 and
10600 ns with none: the full 256-entry walk adds 12.4 to 14.6 us, 48 to 57 ns
per entry, to the send. The two sends differ only in the walk, which runs
under the lock, so this is an estimate of its interrupts-off span taken from
user-side timing, not a timing of the locked section itself. The figure is an emulation timing, not a hardware
budget; it shares the real-hardware gate of the non-preemptible windows above.

### msg_readiov walk over a large message

`viov_to_piov` (kernel/ipc/message-core.c), the walk behind `msg_readiov`, used
to translate every leaf of the client's message in one kernel call, holding the
client's MSG_DELIVERY claim and coalescing a physically contiguous run with no
cap. The walk runs with interrupts on, after `ksys_msg_readiov` drops the
channel lock. Its only kspinlock windows are the two short channel-lock
sections that take and release the claim, and their length does not depend on
the message. But the walk is non-preemptible: the scheduler preempts a kernel
call only at a checkpoint, and a timer trap inside a kernel call only rearms
the timer, so a timer wake of a higher-priority thread waits for the call to
return. `nonpreempt_report()` times only kspinlock windows and does not see it.

The walk now stops before its next step after VIOV_STEP_MAX (128) steps, or
earlier when NEED_PREEMPT shows that an interrupt readied a thread that should
preempt the caller, as long as it has produced a part. A step is one leaf
translation or one iov entry read, and the step that makes the first part is
free, so one call covers about 512 KiB of 4 KiB pages. The call returns the parts so far, and the caller continues at the
offset they reach, so a count below the output capacity no longer means the
message has ended (see `msg_readiov` in sys/rtmux-core.h). In the preemption
inventory the loop is now `bounded`, with `cap:` VIOV_STEP_MAX.

The offset skip is charged and resumable (K21). Each entry the offset skips
costs one step against the same VIOV_STEP_MAX, and the skips and the parts
share one step counter (`steps` in `viov_to_piov`): one call charges at most
128 steps in all, the skipped entries first and the parts with what is left,
with the step that makes the first part free. A
call that spends the skip budget before it has a part cannot return the parts
so far, because it has none, and a return of 0 already means the message has
ended. It returns -1 with EINTR instead, having written how far it got to the
`struct _iov_cursor` the caller passed in the sixth argument. The cursor holds
the index of the entry that has the next unread byte and the bytes of the iov
before it. The caller keeps one cursor per message and passes it to every call;
the kernel starts at the entry it names, so a continuation rereads only that
entry, never the ones before it, and the skips of a whole message add up to
one pass over its entries. A caller that passes no cursor has nowhere to
keep that progress, so a skip longer than the budget fails with E2BIG. The
state lives with the caller, not on the reply-blocked client: an rcvid names a
connection and a thread slot but not one message, so a cursor cached on the
client could not tell a new message with the same iov address from a
continuation. The kernel treats the cursor as untrusted input: an entry past the
part count, a start past the offset, a nonzero start at entry 0, or a nonzero
reserved field fails with EINVAL (the readiov-skip check covers each). A
cursor inside those bounds is accepted, and a wrong one only changes which
bytes of the client's own message the caller's parts describe. The
interface is documented at `msg_readiov` in sys/rtmux-core.h. Entries of zero
length count as skips as well, which also bounds a run of them that used to be
uncharged.

The readiov-skip check measures the case that was worst before: 65536 entries
of 1 KiB, and a call for the last entry. One call took 55.5 ms in the check
before this change (it was 20 to 45 ms on other loaded boots). The check now
asks for the same entry with a cursor and expects EINTR until it arrives, then
walks the whole message from offset 0 with one cursor and 16 parts of room per
call, and requires both to finish in a number of calls linear in the entry
count (the walk has to stay within SKIP_PARTS / 16 calls; a rescan per call
would not). It also checks that a call without a cursor fails with E2BIG past
the budget and still works within it.

The pre-claim iov check of `msg_readv` and `msg_writev`
(kernel/ipc/message.c) was the one loop this did not cover: it read the
caller's own iovec entry by entry with plain loads, with no cap and no
checkpoint. It is now `xfer_iov_check` (kernel/ipc/message.c). It examines at
most XFER_IOV_CHECK_STEP (512) entries per kernel entry, through
`xfer_memchk`, so an unmapped page of the array fails with EFAULT instead of
faulting the kernel, and then restarts the call with KCALL_RESTART. The
prefix already checked is kept on the thread (`iovchk_*`), keyed by the array
and its length, so the restart resumes instead of rereading from entry 0 and a
periodic higher-priority thread cannot starve it. The trap handler drops the
saved prefix at the next kernel call that is not `msg_readv` or `msg_writev`,
so a thread cannot edit entries it has already passed. The check holds no
claim, so a restart has nothing to undo. An array longer than XFER_IOV_LIMIT
fails with EFAULT before any entry is read. The loop is gone, so the
inventory has no entry for it.

The copy that follows the check is bounded the same way. `xfermsg_bounded`
(kernel/xfer/core.c) does at most XFER_STEP_ENTRIES (128) vector entries
stepped over or copied and XFER_STEP_BYTES (8 KiB) bytes in one kernel entry,
then saves a cursor on the thread (`xcur`: the entry index and the offset to
move forward from it, for each vector) and restarts the call through
`xfer_preempt`, which closes the rcvid lookup window the trap handler would
have closed, restores the saved arguments and returns through kernel_exit. The
restart resumes from the cursor instead of skipping msglen bytes again, so
neither the offset skip nor the vectors passed are rescanned; a cursor is used
only for the thread pair and message length that saved it. The offset skip
(`xfer_skip`, and the skip inside `mm_map_xfer`, which returns XFER_MAP_YIELD
with the position handed back) and a run of empty entries count against the
same step. The check's saved state now also records that the vector was
checked, so a restart inside the copy does not walk it again; msg_readv and
msg_writev drop it, the cursor and the restart link on every return.

Each vector entry the same-address-space copy uses is read once into a
snapshot, checked against the process boundary of the vector's owner (not for
roottask or a kernel buffer) and offset against its length, under a fault env
armed around the whole walk, so another thread that rewrites an entry after
the check gets EFAULT and a vector that is unmapped under the call does not
fault the kernel. This covers the other side too, which the call never checked
before: the client's send or reply vector. The short-message branch no longer
reads the whole destination vector to find how much arrived (`xferlen_upto`
stops once the entries add up to the message). `rcvmsg`, unused, and its
unbounded boundary scans are gone.

A step is a span of time, not an amount of work. `xfermsg_bounded` and the
vector scans work for XFER_BUDGET_US (100 us) per kernel entry
(`xfer_step_begin`, `xfer_piece_done`). They look at the clock, and at a
pending preemption, once per piece of work (XFER_STEP_ENTRIES entries or
XFER_STEP_BYTES bytes copied, XFER_SUM_ENTRIES entries scanned), and the budget
runs from the first look, so a transfer that is over within one piece never
reads the clock. A fixed step is too small where the copy is fast and too
large where it is slow. `xfer_memcpy` moves aligned words. The pre-claim
check and the loops that total a send, receive or reply vector are one
function, `xfer_iov_sum` (kernel/xfer/check.c): it reads each entry once under
a fault handler, keeps the prefix it has done and its running total on the
thread (`scan[]`, two of them, as a send has two vectors), and restarts the
call when its step is over. What a call saved to resume from, the scans and
the copy cursor, lives from a KCALL_RESTART to the kernel entry it leads to:
`xfer_begin_call`, at every kernel call entry, drops it unless the entry is
that restart (same call number, same user stack pointer). A message of any
number of entries is copied in steps. Where the paragraphs below name
`xfer_iov_check`, `iovchk_*`, XFER_IOV_CHECK_STEP or XFER_STEP_PARTS_MAX, read
`xfer_iov_sum`, `scan[]`, XFER_SUM_ENTRIES and no limit.

`ipc-roundtrip` times the gap between the restarts of one long call
(`iov-gap`): a high-priority thread is woken from another hart while its own
hart exchanges 65536-entry messages without pause, and the wake is compared
with the same wake over a thread spinning in user space. The wake itself has
a tail of some 14 ms at p99 on QEMU, with or without the exchange,
so the check is on what the exchange adds: both the median and the p99 must
stay within 250 us of the wake alone.

The other callers of `xfermsg` are stepped the same way. Send, receive and
reply (kernel/ipc/fastmsg.c) call `xfermsg_bounded` through `fastmsg_xfer`,
and a copy that uses its step up gives up the claim on the peer under the
channel lock (`fastmsg_step_yield`), honors a wake deferred meanwhile and
returns through the call to be restarted; the trap handler keeps the cursor for
msg_sendv, msg_receivev and msg_replyv as it does for msg_readv and
msg_writev. A message of more than XFER_STEP_PARTS_MAX (4096) entries on
either side is copied in one piece, as each restart would scan both vectors
again, and so is a message that carries capabilities (a native header
installed ahead of the copy, which a restart would install twice). The loops
that total and check a send, receive or reply vector before the copy are not
stepped either. The head of a message the receive peeks at goes through
`xfermsg` and used to clear the restart links the cursor needs, so the peek now
gives them back. The short message branch of msg_readv copies into a
destination of many entries a step at a time (`xfer_cpy_diov_step`), so a
vector of empty entries is not walked to its end; a destination of one entry
or none keeps the one shot copy. The offsets and the cursor are `size_t`, as is the offset
`vm_ops->map_xfer` takes; the byte count of a message stays 32 bit, as the ABI
reports it. msg_sendv checks that its send and reply arrays lie inside the
caller's boundary and are no longer than XFER_IOV_LIMIT entries, as
msg_receivev always has, and fails with EFAULT before reading them.

Not bounded by this: the loops that total and check the send, receive and
reply vectors of msg_sendv, msg_receivev and msg_replyv before the copy are
still not stepped (an array of up to XFER_IOV_LIMIT entries, now at least
inside the caller's space, is read in one kernel entry).

ipc-roundtrip's iov-send, iov-receive-reply and iov-path-big checks cover the
three paths. Over 32 entries of 16 bytes each way a send is one step: the time
from the sender's entry into msg_sendv to the receiver's return from its
receive may exceed the same message in one entry by no more than 250 us at the
p99 (the delivery includes waking the receiver, which a loaded host slows
whatever the kernel does, so the step is judged by its addition). A receive
from a queued sender and a reply are judged the same way: each p99 may exceed
the same message in one entry, timed in the same boot, by no more than 250 us.
The absolute 250 us p99 of the message round trip in the budget table above
applies to hardware runs; on QEMU the wake alone can take longer than that. Over 2048
entries each way both orders of receiver and sender move the bytes through many
restarts. iov-short reads a short message into 64 entries, all empty but the
last, in one step (p99 under 250 us), and into 65536 entries, which move the
same bytes. sendv-array sends with arrays in kernel space, wrapping past the
top of memory and longer than XFER_IOV_LIMIT, which must fail with EFAULT.

ipc-roundtrip's iov-steps check covers the check on 65536 one-byte entries:
the bytes arrive intact through `msg_readv` and `msg_writev`, a bad entry past
the first step and an array whose tail page is unmapped fail with EFAULT, and
a call over exactly one step whose last entry is bad (the longest kernel entry
the check makes) has a p99 under 250 us. On one loaded boot that p99 was
39 us (max 75 us) and the same failure at the end of the whole array took
3.3 ms p99, which is 128 steps.

The copy is checked on the same boot: iov-peer rewrites one entry of the
sender's send vector, then of its reply vector, to a kernel address and
`msg_readv` and `msg_writev` must fail with EFAULT (an unfixed kernel faults on
it and crashes); iov-race flips an entry of the sender's vector between good
and a kernel address from a thread above the receiver while 12 whole calls
read through it, and each call must be a whole good transfer or EFAULT, with at
least one EFAULT, which also shows the long call yields to a woken higher
priority thread between its steps (the unfixed kernel finishes all 12 without
the flipper running); iov-steps times a call of one step of entries (64 entries
on each side) and iov-bytes a call of one step of bytes (8 KiB), both for
readv and writev, and their p99 must stay under 250 us. On boots at a load
average of 24 the step of entries was 94 to 101 us p99 (max 118 to 129 us) and
the step of bytes 127 to 178 us p99 (max 144 to 198 us); on one boot at a load
of 40 the same checks were 185 us and 1.3 ms, which is the host and not the
kernel, as with the other checks here. A whole 65536 entry call takes 33 to
57 ms, in steps of at most 128 entries each.

Measured by ipc-roundtrip's readiov-large check (`scripts/qemu-regress.sh
--mode ipc-roundtrip --timeout 600`). The rdtime span around each call bounds
that call's non-preemptible span and every interrupts-off window inside it.
The runs used a loaded local host, not the reference host, and the loaded
per-call figures sit at its noise floor: the same boot's empty round-trip p99
was about 335 us, and halving the cap to 64 left the call p99 unchanged
(164 / 212 us). All numbers are QEMU-TCG figures.

```perf-evidence
claim: one msg_readiov call over a 64 MiB message no longer walks the whole message without a preemption point
metric: p99 and max latency of one msg_readiov call (rdtime span, upper bound on its non-preemptible span)
command: scripts/qemu-regress.sh --mode ipc-roundtrip --timeout 600 (readiov-large line)
config: local host (48 cores, load average 20 to 35 from other guests), CPUS=1, QEMU 11.0.0 TCG virt 256 MB, bundled OpenSBI, 64 MiB message, 16384-entry output array, 4 walks
baseline: max 7108400 ns (one boot) and max 7780900 ns, p99 6795300 ns (a second boot): the whole message in 1 call per walk, without the step cap (build 11 plus the readiov-large check)
result: VIOV_STEP_MAX 128, 128 calls per walk, 512 calls per boot: max 124000 ns on a quieter boot, then p99 212700 to 260000 ns and max 329300 ns to 2197900 ns on four loaded boots (the 2.2 ms max is host descheduling: same cap, same boot class); the 260000 ns p99 is above the per-call threshold below, so these loaded boots do not settle it and a reference-host run of the readiov-large line is still owed
rollback-threshold: a walk that takes one call or fails to cover the message withdraws the cap claim on any host; a p99 per call above 250000 ns on the reference host withdraws it as well
```

```perf-evidence
claim: a msg_readiov continuation over many short iov entries no longer rescans the entries before its offset, and one call spends a bounded number of steps on them
metric: time of the one call that skips to the last of 65536 1 KiB entries (before), and p99 and max time per call over the cursor walk of the same message (after)
command: scripts/qemu-regress.sh --mode ipc-roundtrip --keep-logs --timeout 900 (readiov-skip line)
config: local host (48 cores, load average 38 to 83 from other guests), CPUS=1, QEMU 11.0.0 TCG virt 256 MB, bundled OpenSBI, 64 MiB message as 65536 entries, 16 parts of output room
baseline: one call 55454600 ns (dev 2892851, readiov-skip), every skipped entry read on every call
result: 1521 calls (512 skip-only calls to the last entry, then the 64 MiB walk): p99 127600 ns, max 377200 ns on the first boot; on the rebased tree p99 157200 and 205700 ns, max 353100 and 1017200 ns on two boots at load 71 to 83 (readiov-large, unchanged by this, read p99 290700 and 295400 ns on the same boots, so those p99s are the host floor)
rollback-threshold: a p99 per call above 250000 ns, or a walk that takes more than SKIP_PARTS / 16 calls, withdraws the claim
```

### Wake-to-dispatch preemption latency and the interrupt-wake gap

The wake-to-dispatch probe measures how long a higher-priority thread waits to
run after it is made runnable, for three wake sources in one run
(tests/userland/rt-latency/preempt-latency.c). Latencies come from the rdtime
counter (exposed to U-mode via scounteren), so the numbers survive the boot
clock stalling. Check: CPUS=8 scripts/qemu-regress.sh --mode preempt-latency
--timeout 300 --keep-logs.

IPC-reply source: a SCHED_FIFO client at priority 40 and server at priority 30
share the boot hart over a fixed-priority channel (so message-driven priority
inheritance does not boost the server to the client priority). The client blocks
in a synchronous MsgSend; the server timestamps just before MsgReply, and the
reply, running in the server's syscall context, preempts the server returning
from it. Validated local CPUS=4 and reference-host CPUS=8, the reply-to-dispatch max and
p99 are a few tens of microseconds (TCG-dependent, so reported not gated), so a
syscall-context wake dispatches a higher-priority thread promptly.

Timer source and IRQ-notification source: a SCHED_FIFO waiter at priority 40
either sleeps to an absolute deadline (timer) or blocks in interrupt_wait for the
goldfish-rtc alarm IRQ (irq), while a priority-8 hog holds the boot hart; a
watchdog at priority 45 on a second hart and the controller on a third let the
probe report rather than hang. Original finding, before the kernel_exit fix
described below (local CPUS=4 and CPUS=8): both interrupt-context wakes had a real
gap. Neither a nanosleep wheel-timer wake nor a hardware IRQ notification preempted
a busy same-hart lower-priority thread once there were more than two harts. Each
waiter took one wake and then stalled; the watchdog survived (so the stall was
cpu0-local, not a system-wide wedge) and named the path, which is the task pass
criterion for an as-yet-unfixed source.

That the IRQ source stalled the same way was the key result: the IRQ path does not
go through the timer wheel, so the gap was not a timer-wheel arm-versus-walk race
as first suspected. The common factor was an interrupt-context wake (STIMER or a
PLIC device IRQ) that readied a higher-priority thread onto a busy same-hart
lower-priority U-mode thread and failed to dispatch it, while a syscall-context
wake (the IPC-reply source) dispatched promptly. The evidence that the IRQ stall
was a preemption failure rather than a delivery failure: the irq-notify probe runs
the identical arm and interrupt_wait loop 50 times with no hog, and this probe
stalled on the second wake once a busy hog was added, so the only difference was
the contending hog.

First cause found and fixed (arch/riscv/exit.c kernel_exit): the trap-exit routed
into kernel_exit when the pending-preempt-prio sentinel was set, but kernel_exit
only actually rescheduled when the resuming thread carried a timeslice or
resched async flag. A busy SCHED_FIFO thread carries neither, so it resumed and
stranded the interrupt-readied higher-priority thread. kernel_exit now reschedules
whenever the sentinel outranks the thread it was about to resume. With this fix
both interrupt-context sources preempt cleanly at CPUS=8 on the authoritative
validation host.

The earlier "CPUS=8 residual" was a local-host measurement artifact, not a kernel
defect. On reference-host, the Linux multi-hart validation host, CPUS=8 preempt-latency
passes 35 of 35 runs with zero waiter stalls and zero setup failures, and it stays
clean under deliberate host oversubscription: 20 of 20 runs idle, 8 of 8 with the
64-core host driven to load average 74, and 7 of 7 driven to load average 285
(about four and a half times the core count). The one non-pass in the extreme
sweep was the QEMU process hitting the outer harness timeout at load average 321,
where the whole guest was too slow to finish a run, which is a harness timeout
rather than a stranded waiter. The stalls seen before were on the local 8-core
macOS host at CPUS=8, where eight vCPUs plus a busy spin hog oversubscribe eight
physical cores far harder than any tested reference-host condition, and the project rule is
explicit that local multi-hart QEMU is invalid for multi-hart claims. A full static
trace of the placement, ready, trap-exit, and dispatch paths had already found them
hart-count-independent and clean (the cross-hart placement and work-stealing
theories are ruled out: select_cpu returns the boot hart for the pinned waiter and
no retarget fires), which is consistent with the runtime result: the same-hart
trap-exit interrupt-wake preemption rule holds at CPUS=8 on the authoritative host.

Second cause found and fixed (cross-hart wake): the same-hart result above does
not cover a wake that fires on one hart and readies a higher-priority thread onto
a different busy hart. An adversarial review flagged, and a cross-hart probe
variant confirmed, a distinct kernel defect there. When ready_default enqueues a
higher-priority thread onto a remote hart it sends IPI_RESCHED, but ipi_handler
treated that IPI as a no-op on the assumption that the wfi wakeup alone
re-evaluates scheduling, which is true only for an idle hart. A hart busy in a
U-mode lower-priority thread took the software-interrupt trap, ran ipi_handler,
and returned straight to the interrupted thread without reaching the dispatch
gate, stranding the readied higher-priority thread on that hart's run queue. With
the cross-hart probe (waiter and hog pinned to a non-boot hart, timer fired from
the boot hart) this stalled 6 of 6 runs deterministically on the reference host at CPUS=8,
while the same-hart configuration passed. Fix (arch/riscv/trap-handler.c):
ipi_handler now marks the running thread for reschedule on IPI_RESCHED, and the
software-interrupt trap routes a U-mode return through the same dispatch gate the
timer path uses, so a busy remote hart dispatches the readied thread instead of
resuming the interrupted one. After the fix the cross-hart probe measures 17 of 18
reference-host CPUS=8 runs (the lone gap is the same 2 s-watchdog multi-hart TCG jitter),
the same-hart configuration stays 35 of 35, and syscall-testing passes 934 of 934.
So the trap-exit interrupt-wake preemption rule now holds at CPUS=8 for both
same-hart and cross-hart wakes on the authoritative host.

The probe runs the cross-hart pass as a standing guard: given a fourth hart it
runs the timer measurement with the waiter and hog pinned to a non-boot hart so
the boot-hart timer readies them across harts, before and independently of the
same-hart pass. A wake that never dispatches is a hard failure in every source
(the watchdog reports it as FAIL; no source passes by naming a gap any more),
and the harness requires a measured result from each of ipc, timer,
timer-crosshart and irq, so a pass that skipped one fails. The cross-hart pass
is skipped cleanly below four harts.

#### Late wakes under TCG: host scheduling, not the kernel

Hard-checking the 50 ms bound at CPUS=8 failed 23 of 30 boots on the local
validation host while every boot completed all its wakes: maxima anywhere from
2 to 123 ms, in every source, including the IPC reply, which involves no
interrupt at all. The host was saturated (48 CPUs, none idle, CPU pressure
40-99%), and QEMU runs one host thread per hart. Three independent methods
attribute the late wakes to the host.

Host attribution. `scripts/vcpu-steal.py` polls every QEMU thread's run-queue
wait (`/proc/<pid>/task/<tid>/schedstat`) each millisecond; the probe writes an
rdtime beacon to the goldfish-rtc after each wake, which QEMU's
`goldfish_rtc_write` trace event stamps with host time, so each late wake has
a window on the host clock (the beacons bound the clock offset to about
15 us). Over 33
boots of the unmodified kernel, 17 measured wakes were more than 50 ms late.
In all 17 the time during which at least one QEMU thread was runnable but not
running covers the window to within 13 ms, and in 15 the wait of the threads
the wake depends on (the hart whose timer fires, the hart running the waiter,
QEMU's main loop) accounts for the excess over the bound by itself. The guest's
logical CPU numbers are not hart numbers: OpenSBI picks the boot hart, which
becomes CPU 0, so the audit maps them through the boot log.

Guest stages. With timebase stamps at the stage boundaries (timer interrupt
due and taken, wheel expiry, spinlock acquisition, reschedule IPI sent and
taken), the delays inside the late windows are spinlock waits: 152 waits of
10-110 ms with interrupts off in 24 boots, all but one on a dispatch lock
(`sched_dpp`), the other on `timer_wheel_slock`, with the vCPU thread of the
spinning hart or of the lock's owner off the CPU for much of the wait (of the
36 waits whose owner was known, the owner's thread was waiting for a host CPU
for at least half of 18). That is lock-holder preemption. It reaches the wake path from
any hart because an idle hart's steal scan (`select_thread_default`) took
every other non-empty hart's dispatch lock (it now skips a queue whose steal
hints show nothing it could take), and because `ready_on_hart` sends the
reschedule IPI under the target's dispatch lock, which in QEMU is an MMIO
write that waits for QEMU's own big lock. No stage showed a wake that was due,
with the harts running, and not delivered.

Deterministic time. Under QEMU's instruction-count clock (`EMU_ICOUNT=1`:
single-threaded TCG, `-icount shift=1,sleep=off`, RTC on the virtual clock) the
host cannot delay the guest. Over fifteen boots the same eight-hart probe then
measured an IPC reply-to-dispatch of 16-180 us, a same-hart timer wake of
0.14-1.1 ms, a cross-hart timer wake of 0.2-0.6 ms and an IRQ wake of
0.08-0.23 ms: a handful of distinct values that repeat from boot to boot, none
within a factor of 45 of the bound. What this cannot show is a race: harts interleave only at
translation-block boundaries there.

Quiet host. When the other load on the same host stopped (CPU pressure under
2%), twelve of twelve eight-hart multi-threaded boots passed with the audit
off and the bound checked strictly by the guest. The worst maxima over the
twelve were 0.15 ms (ipc), 1.3 ms (timer), 4.6 ms (timer-crosshart) and 1.1 ms
(irq), against 50-230 ms for the same binaries an hour earlier under load.

What the gate proves now. The bound itself is unchanged.

- `EMU_ICOUNT=1 CPUS=8 scripts/qemu-regress.sh --mode smp-invariants` checks
  the bound in the guest, strictly, on a clock the host cannot disturb. It
  proves that each wake path, run to completion, dispatches within the bound.
- The multi-threaded run proves that no wake is lost or stalls with the harts
  truly parallel, and audits every wake over the bound. A sample is INVALID,
  excluded and reported, never passed, when the proven host wait of its
  wake-path threads covers the excess; each phase must keep 75% of its samples
  valid. It is a FAIL when no QEMU thread's wait covers the excess: the harts
  were running and the wake was late. When only other QEMU threads' wait covers
  it, lock-holder preemption is possible but schedstat cannot show who held a
  lock, so the sample is UNDECIDED and the whole run is invalid: repeated,
  counted, and never a pass. Without host data (no schedstat, no trace event)
  every over-bound sample is a failure, as before.

The audit under-credits by construction: a wait counts only where two polls
prove it. On a saturated host it therefore reports invalid runs rather than
passes, and a rare late wake caused by the guest can hide in an invalid run
there; the icount run and a less loaded host are what catch it.

The detector is tested against a real stall: on a CONFIG_DEBUG_INJECT kernel,
`preempt-latency --inject-stall 300` holds the waiter's hart with interrupts off
for 300 ms in the middle of the cross-hart pass and passes only if the pass
reports the late wake (part of `--mode debug-inject`). Under the host audit the
same stall is refused as a FAIL, because the hart's thread was running.

### Periodic task lateness under abuse

`make check-rt-abuse` (`--mode rt-abuse`, then `rt-abuse-instr` on a
`CONFIG_INSTRUMENTATION=y` kernel) runs a critical task for 10 000 periods of
1 ms: its own process, SCHED_FIFO 60, sleeping to an absolute deadline
advanced by one period each time (`rt_abuse_critical`,
`tests/userland/rt-abuse.c`). Lateness is the CLOCK_MONOTONIC wake minus that
deadline; a deadline is missed when the lateness exceeds the budget. Around
it, from before its first period to after its last: a CPU hog at each of
priorities 1 to 9 (bursts of 4 ms with 4 ms sleeps, so all nine run on four
harts), the crash storm of `crash-storm` one child after another, NVMe reads
of p8 with write-and-verify on p7, console bursts of 16 lines every 50 ms,
and, a quarter of the way in, the containment scenario (a server denied the
remote IPC registration it was never granted, then faulting with SIGSEGV,
reaped and restarted by its supervisor, its old connection failing EBADF, the
logger recording the recovery), followed by one `/dev/shmem` fill written at
priority 30 until it is refused with ENOMEM, held 100 ms and released; the
fill is over once `pa.free_bytes` is back within 8 MiB of its level before
the fill, which must take at most 1 s.
`scripts/rt-abuse-check.py` holds the ordered events, the miss count and the
load and counter figures. The budget needs uncontended vCPUs: on a host that
starves the guest (QEMU pinned to two cores beside four busy loops averaged
118 ms late) the miss is the host's. When the guest reports a lateness over
the budget, `qemu-regress.sh` asks whether the host's run-queue wait explains
it. With `--host-audit` (set by the harness) the critical task writes the low
32 bits of `rdtime` to the goldfish-rtc `CLEAR_ALARM` register twice every
eighth period, which QEMU stamps with host time (`-trace goldfish_rtc_write`),
and prints each miss (up to 512) as an `rt-abuse-wake: critical over-bound` line
with the ticks around its clock read. `scripts/vcpu-steal.py audit` places each
miss on the host clock and counts the run-queue wait of the QEMU threads inside
that wake's own window (the sampler polls every 10 ms, every millisecond once
the beacons start). When a thread's wait grew by more than the time measured
between two polls, it was already waiting at the first, and that part is placed.
Any other growth is counted by thread, less the part that may be from before the
window, so waits in short turns add up.
The critical task is not pinned, so no hart is named for a wake: a miss that
some thread's wait covers, over the budget, makes the run invalid (exit 3, not
counted, repeated by `--repeat`), and one that no wait covers leaves the failure.
With no RTC delegated, or more than 512 misses, it falls back to comparing
the worst lateness (`max_ns`) with the largest wait any one QEMU thread
accumulated over the whole run (`scripts/vcpu-steal.py window`; wait of at least
twice the lateness is invalid), which is coarser: it cannot place a wake, and a
quiet host's few tens of ms of wait over the run can excuse a miss. The sum of
the lateness over periods is not used: a stall makes every following period late
by its backlog, so the misses of one stall are consecutive and each is audited.
Measured with QEMU pinned to three cores beside two busy loops: with the 10 ms
poll alone every miss of a run was a failure (the audit then counted no wait
shorter than the poll), with the 1 ms poll the same run was invalid (23 undecided misses,
the host's wait covering 8 to 21 ms of each). The beacons are two device writes
every eighth period, after the wake is measured. The sample files are kept as
the `runtime-logs-rt-abuse` artifact for 14 days when the leg fails, so the
audit can be re-run on them by hand; the whole-run `window` counts wait from the
start of QEMU, boot included. QEMU runs with a 256 MiB TCG translation cache
(`EMU_TCG_TB_SIZE`), since the storm keeps spawning fresh images.

`rt-abuse-hog` (`make check-rt-abuse`, `qemu-regress.sh --mode rt-abuse-hog`) is the audit's own negative control. The guest runs the critical task with beacons, then one SCHED_FIFO 62 hog per hart for 150 ms (62 is below the supervisor at 63 and above the task at 60; 63 is the highest user priority), so the task cannot run and its wakes are late for a reason the host does not share. The mode passes only when `vcpu-steal.py audit` refuses to excuse them (exit 1); on a quiet host that was 139 wakes, each with no wait in its window. A pass or an undecided answer means the host's own waits cover the wakes, and the run is INVALID, not a pass: nothing can be concluded about the audit on a host that stalled QEMU at the same moment. Without the host audit (no run-queue accounting, or a QEMU without the `goldfish_rtc_write` trace event) the mode fails instead of skipping, since it would prove nothing.

Per-class irq-off p99 on 2 harts, ten `rt-check-instr` runs each, before and after the `object_free` change that returns surplus souls to the heap after dropping `soul_slock`. Values are the mean of the `irqclass:` p99 samples and the largest class maximum seen, both in microseconds. Class 13 (SOUL) fell from 526 samples at 147 us to 2 samples at 51 us; two samples cannot support a p99, so the 51 us figure is not evidence of improvement and needs a longer repeat. Class 6 is the largest outlier either way (worst span 8.0 ms before, 20.4 ms after, in one ten-run set), so it is not attributed to this change but needs a longer repeat before it is called noise.

| class | before: samples, p99 / max (us) | after: samples, p99 / max (us) |
|---|---|---|
| 13 | 526, 147.0 / 1202 | 2, 51.2 / 78 |
| 6 | 437, 55.1 / 7960 | 429, 61.0 / 20382 |
| 2 | 568, 45.6 / 1456 | 489, 43.2 / 657 |
| 5 | 250, 44.4 / 953 | 346, 42.1 / 907 |
| 15 | 66, 34.9 / 486 | 85, 37.0 / 256 |

Only the five classes with the highest mean p99 are listed. A class is reported only when it was among the three highest of its hart in a sampled report, so a missing class or a low sample count means it was rarely on top, not that it had no irq-off spans.

Longer repeat at commit `15d3df5d` with the default `.config` (`make defconfig`), run one stream at a time on a 64-thread host with no other load from this work: ten 1-hart and twenty 2-hart `rt-check-instr` runs, all passing. Mean of the `irqclass:` p99 samples and the largest class maximum, in microseconds, for the three classes with the most samples plus SOUL for comparison.

| class | 1 hart: samples, p99 / max | 2 harts: samples, p99 / max |
|---|---|---|
| 6 INTREVENT | 615, 29.7 / 4872 | 849, 44.8 / 11086 |
| 14 MEMPART | 555, 60.4 / 1460 | 991, 33.7 / 1348 |
| 2 TURNSTILE | - | 1017, 37.9 / 799 |
| 13 SOUL | 1, insufficient samples / 71 | 9, insufficient samples / 142 |

INTREVENT's largest span per run is 3.4 to 4.9 ms at one hart and 5.2 to 6.3 ms at two harts, with one 11.1 ms run in twenty. The 20.4 ms seen once in the earlier ten runs did not recur in thirty, but the maxima include host descheduling and no per-run host evidence was kept, so its cause stays unresolved: it is not shown to come from the `object_free` change, which does not touch that class, and it is not shown to be noise either. A later repeat should keep `vcpu-steal.py` samples. The PR #74 measurement (ten 4-hart `check-rt-instr` runs, not repeated here) had MEMPART p99 rise from 12.8 to 25.6 us and its worst span from 0.74 to 2.4 ms while SOUL p99 fell from 51 to 6.4 us. That is consistent with the soul return moving its heap walk from SOUL to MEMPART, but total irq-off time per run was not measured before and after, so "moved, with no net gain shown" is an expectation, not a proven conservation. Only the interrupt-enabled path moved: a caller that already has interrupts off (trap context) still returns the soul under `soul_slock`, so that walk stays attributed to SOUL. The heap walk is accepted provisionally at a 2.5 ms worst span (the 2.4 ms 4-hart figure above plus margin) for the interrupt-enabled path, until a gate or a 4-hart rerun shows otherwise.

A 4-hart and a 2-hart repeat of ten `rt-check-instr` runs each at commit `726a4265` with the default `.config` (one stream at a time) gave, as mean of the `irqclass:` p99 samples and the largest class maximum in microseconds:

| class | 4 harts: samples, p99 / max | 2 harts: samples, p99 / max |
|---|---|---|
| 2 TURNSTILE | 464, 40.2 / 935 | 548, 38.8 / 857 |
| 14 MEMPART | 400, 42.3 / 1314 | 506, 38.9 / 1314 |
| 6 INTREVENT | 554, 35.8 / 9253 | 456, 44.2 / 7393 |

The per-run TURNSTILE maximum is 0.36 to 0.94 ms at four harts and 0.15 to 0.86 ms at two, below MEMPART's 1.3 ms and INTREVENT's, so TURNSTILE is not a hot span and needs no change. MEMPART's four-hart worst span of 1.3 ms is under the provisional 2.5 ms budget above (the earlier 2.4 ms four-hart figure was a different set of runs). INTREVENT reached 9.3 and 7.4 ms, the same order as the 8.0 ms before the `object_free` change. A later repeat with host steal samples (next paragraph) shows it is not host descheduling. One of the twenty runs failed the `teardown-span` ratio gate at 1.206 against 1.2 (base median 2.9 us, full table 3.5 us, the other nineteen between 0.91 and 1.04).

Host attribution for INTREVENT. `QEMU_REGRESS_STEAL_SAMPLE=1 scripts/qemu-regress.sh --mode rt-check-instr` samples every QEMU thread's run-queue wait every 4 ms. Twenty runs (ten at four harts, ten at two) put INTREVENT's largest span on hart 0 every time: 7.3 to 9.9 ms at four harts and 5.4 to 6.3 ms at two, with a 26 ms, a 632 ms, a 838 ms and a 1.04 s outlier in four runs. The largest per-sample host wait in each run was 3 ms or less, and 0.1 to 0.7 ms in most, so the spans are not QEMU threads waiting for a host core (a wait of that size cannot cover a 7 to 10 ms span, nor the outliers). Other harts stay at or below 2 ms. The cause is therefore something hart 0 does under that lock or a TCG stall the run-queue counters cannot see; it is unresolved and stays open.

The cause was the measurement. The INTREVENT window is the whole timer trap on a hart (`irqoff_open` at trap entry), and the once-a-second report (`nonpreempt_report`, `process_shutdown_report`, the `[deadline]` line, one `irqoff:` line per hart and up to three `irqclass:` lines every eighth report) runs inside it on hart 0, the boot hart. Its console output, several milliseconds in QEMU and longer when the host stalls the console, was counted as that window's span; the span grew with the hart count because each hart adds a line, which fits 5 to 6 ms at two harts and 7 to 10 ms at four. The report now closes the window first (`irqoff_suspend`), so its own printing is not measured. Two four-hart `rt-check-instr` runs afterwards put INTREVENT's largest span at 1.4 to 1.5 ms, and the worst span of any class at 1.5 and 3.0 ms. The console output still delays hart 0's interrupts by that time once a second on an instrumented kernel; a plain kernel prints none of it.

The first 1-hart attempt timed out only because it ran in parallel with another stream; run alone it passes.

Measured on the reference host, 4 vCPU, five plain boots and three
instrumented ones, host load average 3.9 to 5.5 on 64 cores. Plain: worst
cases 4.99, 4.98, 4.79, 2.20 and 4.30 ms, p99 1.09 to 1.16 ms; the periods
around the fault and the restart (115 to 168 of them) at most 2.46 ms.
Instrumented: worst cases 5.32, 8.16 and 9.80 ms, p99 1.16 to 1.24 ms, the
fault window at most 1.67 ms. 66 to 76 % of periods wake 100 to 250 us late;
117 to 177 per run (1.2 to 1.8 %) wake more than 1 ms late, none more than
5 ms on the plain kernel and 4 to 6 per run on the instrumented one. The
figures are TCG timing on a shared host, not the kernel's: they
are a functional bound for QEMU, and the hardware budget needs the board run
below.

```rt-budget
class: periodic task lateness under abuse
command: make check-rt-abuse (guest: syscall_testing --rt-abuse; 10000 periods of 1000000 ns, SCHED_FIFO 60)
config-hash: sha256:68e739792f427f496cf055c779524fa60344b6631025179fe8a8b6dd0e8409b2
target: qemu-system-riscv64 8.2.2 virt, 4 vCPU, 256M, TCG multi-thread, tb-size 256 MiB
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4f3c6a3 plus the rt-abuse harness of this change
samples: 50000
max-ns: 4989000
p99-ns: 1160200
budget-ns: 20000000
histogram-artifact: artifacts/rt/qemu-virt-rt-abuse.txt
```

```rt-conditions
class: periodic task lateness under abuse
board: qemu-system-riscv64 8.2.2 virt, multi-threaded TCG, 256 MiB translation cache, 256M guest
harts: 4
load: hogs at priorities 1-9, crash storm, NVMe read and write-verify, console bursts, a server fault and restart, a /dev/shmem fill to ENOMEM; host load average 3.9-5.5 on 64 cores
duration: 50000 periods of 1000000 ns (five boots of 10000)
method: wake minus absolute deadline on CLOCK_MONOTONIC, deadline advanced one period per wake (tests/userland/rt-abuse.c rt_abuse_critical); max over all periods
instrumentation: none
max-ns: 4989000
p99-ns: 1160200
budget-ns: 20000000
```

```rt-budget
class: periodic task lateness under abuse, instrumented kernel
command: make check-rt-abuse (mode rt-abuse-instr, CONFIG_INSTRUMENTATION=y; same guest)
config-hash: sha256:68e739792f427f496cf055c779524fa60344b6631025179fe8a8b6dd0e8409b2 plus CONFIG_INSTRUMENTATION=y
target: qemu-system-riscv64 8.2.2 virt, 4 vCPU, 256M, TCG multi-thread, tb-size 256 MiB
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4f3c6a3 plus the rt-abuse harness of this change
samples: 30000
max-ns: 9803200
p99-ns: 1241300
budget-ns: 20000000
histogram-artifact: artifacts/rt/qemu-virt-rt-abuse-instr.txt
```

```rt-conditions
class: periodic task lateness under abuse, instrumented kernel
board: qemu-system-riscv64 8.2.2 virt, multi-threaded TCG, 256 MiB translation cache, 256M guest
harts: 4
load: as the plain row; host load average 3.9-5.0 on 64 cores
duration: 30000 periods of 1000000 ns (three boots of 10000)
method: as the plain row
instrumentation: CONFIG_INSTRUMENTATION=y
max-ns: 9803200
p99-ns: 1241300
budget-ns: 20000000
```

The QEMU functional budget is 20 ms (`RTA_BUDGET_NS`, held again by
`scripts/rt-abuse-check.py`): twice the worst case of the twenty boots run
while building this harness, the instrumented 9.80 ms, since shared runners
stretch the TCG tail. It is what the gate's zero-miss rule and the
instrumented-against-plain comparison (worst cases within one budget of each
other; 4.81 ms apart here) are held to, and it is not a hardware figure. The
comparison cannot fail once both boots have passed, since each worst case then
lies between 0 and the budget: it records that the instrumentation stays
inside the functional budget, not how much it costs. An overhead bound
tighter than the budget needs the board figures.

The authoritative budget for this class is a board figure: the same guest on a
named FU740 (or other [hw] board) for at least 1 000 000 periods, with its
conditions block. That run has not been made; it is open.

### Periodic task lateness over a soak

A soak (`tests/userland/soak.c`; docs/kstats.md "Soak census") runs rt-abuse's
critical task, SCHED_FIFO 60 with a 1 ms period on an absolute deadline
(`rta_next_period`), for as long as the full suite runs in laps beside it, on
one hart. A wake later than `SOAK_BUDGET_NS` is a miss; the census reports the
misses and the latest wake of each interval, and `scripts/soak-check.py` holds
both.

rt-abuse's 20 ms budget does not hold here, and not because of the kernel. On
one hart under the suite the latest wakes come in a few runs a lap of 20 to
40 ms, which QEMU's whole translation-cache flushes explain (the suite keeps
spawning fresh images; the stall grows with the cache, scripts/emu.sh): one lap
measured 31.7 ms worst with a 256 MiB cache and 56.2 ms with 64 MiB (many more,
shorter flushes), and on four harts 40.6 ms. On QEMU's instruction-count clock,
which a flush cannot delay, the worst was 26.7 ms, a dense run of 17 ms wakes in
the vfs suite: kernel work on one hart that no flush explains, open below.

The soak therefore runs on the instruction-count clock (`EMU_ICOUNT=1`, set by
`--mode soak`; `EMU_ICOUNT=` turns it off). On the host's clock a hosted CI
runner stopped the guest for 412 ms twice in one 8-lap proxy, and 74 ms in
pairs, each time in the vfs suite's `spawn_concurrent 8x100`; 30 rounds of that
case alone under the critical task woke at most 106 ms late on the reference
host's clock and 1.18 ms late on the instruction-count clock. A whole 8-lap soak
there, the census every second: 1 225 861 periods, no miss, worst 24.6 ms,
p99.9 at most 13.3 ms, in 20.4 minutes of guest time and 22.5 of the host's.

That clock removes the emulator's stalls, not every miss. Two hosted proxies on
it (Actions runs 47308450688 and 47519188832) woke the task 459 to 460 ms late
once each, in lap 7. Local soaks reproduced the stall, 345 to 346 misses, as the
notifications suite ended and the capgate suite began, and showed its cause: a
thread running above the task's priority. The prio-loan suite polls at
SCHED_FIFO 62, and a roottask pool worker created while serving it keeps 62 as
its base. A process spawned through such a worker took the
worker's running priority as its termination priority, so the disconnect notice
of the notifications suite's killed client lent 62 to the suite thread that
received it, which ran above the task until its next receive. A process's
termination priority is now the one its first thread inherits from the spawner
(`kernel/thread/lifecycle.c`), and a thread that exits leaves there what it
would pass to a new thread, not a notification or PI loan it holds
(`kernel/sched/thread.c`). The notifications suite's three `disconnect notice`
priority cases check the spawner's, the loan on exit, and the priorities
ThreadDestroy refuses to store.

Open: a libc pool worker still keeps as its base the priority of the client
whose request grew the pool. The worker that grows a pool has just received a
request, and a thread created while its creator serves one inherits the
client's priority (`kernel/thread/lifecycle.c`). Until it exits it serves
everyone at no less than that, in roottask and in the other pool servers, so a
worker based above a periodic task delays it for as long as each request runs.
A pool started at SCHED_FIFO 10 and grown by a SCHED_FIFO 62 request gives the
new worker base 62. Creating every worker with an explicit attribute holding
the starter's base, fixed at `thread_pool_start`, gives it 10 and keeps
syscall-testing passing on four harts. On one hart, on two runs, the same four
cases then failed: three capgate checks (`notification priority reject each
undefined bit`, bit 8 changed an object count; `timer timeout rejects undefined
event notify bits`; `invalid timeout event does not allocate a timer`, where the
system-wide timer count fell, 42 to 41 and 44 to 43, across a call that
returned `EINVAL`) and the signals suite's `eintr_remote`, whose child exited
with 102: its yield loop ran out before the reader reported back. Those suites
run at SCHED_FIFO 20, where the sync suite leaves them, above roottask's
round-robin 10. One hypothesis, not yet traced, is that a worker based below
its client is still counted busy after its reply, so the pool grows or sheds
threads inside the checks' count windows; which thread allocated or freed the
timers, and where the remote signal or the reader stalled, is not known.

Open: `ksys_thread_destroy` (`kernel/sched/thread.c`), once it has found its
target, sets the process's termination priority, not only for a process's last
thread: to an explicit priority it accepts, else to what the calling thread would pass to
a new thread (its client's priority while it serves a request, else its base).
`ksys_thread_destroyall` does not set it. A high-based pool worker that exits
leaves its base on the server's later disconnect notices until another thread
exits.

The following inventory summarizes selected, previously recorded deadline
observations. Clock modes and image identities are unrecorded where indicated.
An incomplete capture does not establish a responsible kernel path. Gate
thresholds and original failed verdicts are unchanged. `SOAK_BUDGET_NS` and
the checker ceiling for `crit.window_ns` are both 115 ms on QEMU; neither is
a hardware or 1 ms realtime guarantee.

Short hashes in this table name pre-rebase development revisions that are not
part of the published history.

| Run or evidence | Clock / configuration | Suite and observed lateness | Capture and remaining uncertainty |
|---|---|---|---|
| Historical main `0069354` and two ci-flake-sweep failures | Likely wall-clock QEMU: warnings, no icount harness note | 9,352 / 5,153 / 845 misses; suite of the clusters unknown | No comparable suite timestamps; historical capture cannot attribute the clusters. |
| Earlier ci-flake-sweep pass | Clock mode not recorded here | Zero misses; maximum 41.7822 ms | An earlier pass does not explain the historical failures. |
| Later eight-lap debug-injection pass | Local debug-injection configuration; clock mode not recorded here | 1,306,994 periods, zero misses; maximum 70.899 ms | Different configuration; one run does not establish three consecutive eight-lap passes. |
| Hosted run recorded by `069d64c` | icount, per the commit record | About 460 ms late as the signals suite ended | The temporal association does not by itself establish the executing path. |
| Earlier three timestamped workflow-config proxies | Workflow configuration, timestamped image before `a738d8b`; clock mode not recorded here | Zero misses; maxima 23.997 / 23.855 / 25.211 ms | Three numeric passes on that earlier workload do not explain historical misses or validate the later workload. |
| Marker guest | Clock mode not recorded here | No late episode | The correlator rejected the capture after 36,020 trace buffers were lost; individual call absence cannot be inferred. |
| Instrumented one-lap trace | Instrumented guest; clock mode not recorded here | `prio-loan`: 70.120 ms late episode, zero misses | 38,050 trace buffers lost; a missing long-call record neither identifies nor excludes a path. |
| Selective one-lap trace | Guest configuration and clock mode not recorded here | `prio-loan`: 63.098 ms episode; one returning kcall >=1 ms elsewhere was 5.092 ms | No buffer gaps detected, but individual loss, non-returning calls and shorter calls remain possible; the one-lap soak gate failed for insufficient samples. |
| One-hart priority sampler | Debug-injection diagnostic; clock and complete image identity not recorded here | `prio-loan`: 62.7923 ms episode; sampled roottask workers at FIFO 62 | Samples are points, not continuous ownership; bounded table later overflowed. |
| Later priority sampling and loader-name probe | Debug-injection diagnostics; image variant and clock not recorded here | Episodes of 68.5084 and 68.7446 ms; sampled FIFO-62 `/bin/inject` children | Point samples, some suppressed; probe logging may perturb timing. These debug-injection observations do not attribute misses on the workflow configuration. |
| Debug-injection-off partial lap | Workflow-like diagnostic; clock not recorded here | No late episode; maximum 4.0544 ms; one FIFO-62 roottask worker sampled after `prio-loan` | A point sample does not attribute the hosted misses. |
| Integrated-draft sparse proxies | Same retained kernel/configuration; minute census; clock mode not recorded here | Zero misses in all three; one failed four resource-trend limits | Two passed fully; earlier initramfs archives were overwritten, so their identity to the later repack cannot be proven. Zero deadline misses do not explain the failed trends; their cause remains unresolved. |
| Dense diagnostic | One-second census; same recorded kernel/config as sparse runs, complete source identity not retained; repacked initramfs; clock mode not recorded here | 1,024,414 periods, zero misses; maximum 68.2578 ms | Full checker passed; identity to overwritten earlier archives is unproven. Dense observation perturbs the workload; offset replay measures sensitivity, not a failure probability or historical cause. |
| One-lap anchor, natural-holder and forced-holder diagnostics | Natural and forced runs used one-hart icount; anchor clock not recorded here | Guest workloads reported zero misses; the natural-holder run did not overlap its logged census reads | Anchor analysis was INCONCLUSIVE; the unchanged soak checker failed natural/forced runs for insufficient samples. The forced hold perturbs scheduling; none identifies the earlier failure. |
| Unforced timestamped runs 1 and 3 | `104f9cc` plus a local patch not included here; same preserved image, one-vCPU TCG, icount shift 1; normal minute census | Both checker passes, zero misses; maxima 24.8253 / 23.7128 ms | No census-read overlap with recorded holder outer windows. The comparison excludes census drain/output; timestamp reads and diagnostic output can perturb scheduling. It does not prove absence of other overlap or identify the old misses; an intervening crashed run reset the consecutive-run count. The local image-hash record is not included here. |

The inventory does not establish whether the run recorded by `069d64c` is
one of the hosted runs discussed above; the local cause described above is
not attributed to that inventory row. These observations do not establish
the three-run acceptance criterion.

```rt-budget
class: periodic task lateness over a soak, instruction-count clock
command: scripts/qemu-regress.sh --mode soak --laps 8 --soak-interval 1 (EMU_ICOUNT=1 by default; guest: syscall_testing --soak 0 8 1; periods of 1000000 ns, SCHED_FIFO 60)
config-hash: sha256:e24c18d8787f0843298e38832a3744beaac12842614ac39a64bca0cce5bccfdb
target: qemu-system-riscv64 11.1.4 virt, 1 vCPU, 256M, TCG single-threaded, icount shift=1 sleep=off, tb-size 256 MiB
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 26aba14
samples: 1225861
max-ns: 24635900
p99-ns: 9216000
budget-ns: 115000000
histogram-artifact: artifacts/rt/qemu-virt-soak-icount.txt
```

```rt-conditions
class: periodic task lateness over a soak, instruction-count clock
board: qemu-system-riscv64 11.1.4 virt, TCG single-threaded on the instruction-count clock (shift 1, sleep off), 256 MiB translation cache, 256M guest
harts: 1
load: the full syscall_testing suite in 8 laps beside it, a census every second at SCHED_FIFO 40; the reference host
duration: 1225861 periods of 1000000 ns (one boot, 8 laps, 20.4 minutes of guest time)
method: wake minus absolute deadline on CLOCK_MONOTONIC, deadline advanced one period per wake (tests/userland/rt-abuse.c rta_next_period); max over all periods
instrumentation: none
max-ns: 24635900
p99-ns: 9216000
budget-ns: 115000000
```

The two blocks below were taken on the host's clock (`EMU_ICOUNT=` reproduces
them).

Measured on the reference host, 1 vCPU, 256 MiB translation cache: two soaks of
8 laps (34 minutes each), the census every second. The first, on a suite that
left four threads unjoined each lap, had a worst wake of 42.07 ms, and from its
third lap on thousands of wakes over 10 ms in the vfs suite. The second, with
those threads joined, 2 082 491 periods: worst 56.87 ms, nine wakes over 42.5 ms,
all in one 12-second burst of lap 5; 1.6 % of periods over 10 ms, each stall
leaving a run of late periods behind it while the task catches up. The p99 lies
in the histogram's last bucket (over 10 ms), so the block gives the worst case
as its bound.

```rt-budget
class: periodic task lateness over a soak
command: EMU_ICOUNT= scripts/qemu-regress.sh --mode soak --laps 8 --soak-interval 1 (guest: syscall_testing --soak 0 8 1; periods of 1000000 ns, SCHED_FIFO 60)
config-hash: sha256:3c489b754680525b714b09d2bd77cd40314abc36dbd2879972a5f7e0845def3f
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 256M, TCG, tb-size 256 MiB
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: b165399 plus the soak harness of this change
samples: 2082491
max-ns: 56870700
p99-ns: 56870700
budget-ns: 115000000
histogram-artifact: artifacts/rt/qemu-virt-soak.txt
```

```rt-conditions
class: periodic task lateness over a soak
board: qemu-system-riscv64 8.2.2 virt, TCG, 256 MiB translation cache, 256M guest
harts: 1
load: the full syscall_testing suite in 8 laps beside it, a census every second at SCHED_FIFO 40; host load average under 3 on 64 cores
duration: 2082491 periods of 1000000 ns (one boot, 8 laps)
method: wake minus absolute deadline on CLOCK_MONOTONIC, deadline advanced one period per wake (tests/userland/rt-abuse.c rta_next_period); max over all periods
instrumentation: none
max-ns: 56870700
p99-ns: 56870700
budget-ns: 115000000
```

The soak's threshold is 115 ms (`SOAK_BUDGET_NS`, also the `crit.window_ns`
ceiling `scripts/soak-check.py` reads): twice that worst case, as rt-abuse's is
twice its own. It is a QEMU functional threshold: a bound on the emulator under
this load, not a 1 ms real-time claim. The task's period is 1 ms, and nothing
here says a wake comes within it. What the task does see is in its lateness
line (`soak critical: lateness`): p50, p99 and p99.9 as the upper edge of a
12.5 %-wide bucket, the exact worst wake, and the longest run of consecutive
wakes each more than a period late, which is how many periods the worst stall
cost. The checker prints them. The open items are the instruction-count run's
17 ms spans, the two priority items above, and a board run.

The census's own perturbation, measured once: three soaks of 8 laps on one
hart, the same build and the same 256 MiB translation cache (qemu-system-riscv64
11.0.2), differing only in the census interval.

| Census interval | Samples | Periods | p50 | p99 | p99.9 | Worst wake | Longest late run | Episodes over 57.5 ms | Laps |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 s | 1798 | 1890805 | <= 128 us | <= 11.26 ms | <= 18.43 ms | 26.69 ms | 26 periods | 0 | 5 passed, then 3 failed on a connection leaked in lap 6 (docs/kstats.md) |
| 60 s (the soak's) | 33 | 1868837 | <= 112 us | <= 320 us | <= 1.54 ms | 12.91 ms | 13 periods | 0 | 8 passed |
| 600 s | 5 | 1870231 | <= 112 us | <= 7.17 ms | <= 14.34 ms | 68.44 ms | 68 periods | 1 (12 periods) | 8 passed |

A census every second costs the hart a sample of 37 ms median, up to 423 ms,
every second. It moved the lateness tail (p99 from 0.3 ms to 11 ms against the
60 s run) and left no miss. A census every minute and one every ten minutes do
not order the way perturbation would: the ten-minute run had the worse tail and
the worst wake of all three, 68.4 ms, in lap 5, with 68 late periods behind it
(12 of them over half the threshold). So at the soak's cadence the census is
lost in the run-to-run spread of QEMU's stalls, and the worst wake is that
spread's, not the census's. The 68.4 ms wake is over the 56.9 ms the threshold
was set from, and under the threshold, as the factor of two is meant to allow.
The 1 s run's lap 6 leak appeared during the vfs suite's own cases, and its
cause is open (docs/kstats.md "Soak census tolerances").

```rt-budget
class: periodic task lateness over a soak, a census every minute
command: EMU_ICOUNT= scripts/qemu-regress.sh --mode soak --laps 8 (guest: syscall_testing --soak 0 8 60; periods of 1000000 ns, SCHED_FIFO 60)
config-hash: sha256:3c489b754680525b714b09d2bd77cd40314abc36dbd2879972a5f7e0845def3f
target: qemu-system-riscv64 11.0.2 virt, 1 vCPU, 256M, TCG, tb-size 256 MiB
platform: qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: a4d35b0 plus the soak fixes of this change
samples: 1868837
max-ns: 12907800
p99-ns: 320000
budget-ns: 115000000
histogram-artifact: artifacts/rt/qemu-virt-soak-60s.txt
```

```rt-conditions
class: periodic task lateness over a soak, a census every minute
board: qemu-system-riscv64 11.0.2 virt, TCG, 256 MiB translation cache, 256M guest
harts: 1
load: the full syscall_testing suite in 8 laps beside it, a census every minute at SCHED_FIFO 40
duration: 1868837 periods of 1000000 ns (one boot, 8 laps)
method: wake minus absolute deadline on CLOCK_MONOTONIC, deadline advanced one period per wake (tests/userland/rt-abuse.c rta_next_period); p99 the upper edge of its 12.5 % bucket (tests/userland/soak.c lat_bucket), max exact
instrumentation: none
max-ns: 12907800
p99-ns: 320000
budget-ns: 115000000
```

### RLIMIT_CPU stop

RLIMIT_CPU is checked by the tick (`clock_handler`): it bills the running
thread and flags it when its process's charge is past `max_cpu_time`. The
flagged thread enters `resched_default` on its way out of the interrupt, which
disarms the limit, records the process's user time, and kills the process the
way an unhandled fault does (`deliver_fault`). `kernel_exit` then takes the
KILLSELF special return before the thread resumes, so the thread that saw the
limit never runs in user mode again. A busy hart ticks every resolution, so a
process's user time stops at most one tick past its limit, plus whatever the
hart did not run of that last tick (below).

What the kill costs after the decision is kernel work, and it is read as
system time (`process_system_time`, which the reap folds into the parent):
the fault report on the console, waking the process's blocked threads on
other harts, the teardown. It is not small. At 4 harts under QEMU with the
host loaded (CPU pressure about 50%), a spinner's stop was measured at each
stage with timebase stamps: the tick saw the charge a median 1.4 ms past a 1 s
limit, then `deliver_fault` took 0.2 to 29 ms, nearly all of it in the
`ready()` of the child's libc thread blocked in a receive, which crosses to
another hart (a reschedule IPI is an MMIO write that waits for QEMU's big lock,
see "Late wakes under TCG" above); the report itself took 0.8 to 1.6 ms (on
hardware, 95 bytes at 115200 baud take 8 ms). The thread then ran on in user
mode to its next interrupt, one more tick. Billed as user time, that made 33 of
40 stops land 12 to 50 ms past the limit against a 10 ms tolerance. Taking the
kill at once and billing it as system time, 40 of 40 stops on the same host,
less loaded (CPU pressure 3 to 13%), landed 0.02 to 1.4 ms past the limit in
user time, with 0.2 to 35 ms of system time.

What this does not bound. The charge is timer time while the thread is
current, so a stretch in which the hart did not run at all is charged too:
under TCG on the host's wall clock that is the vCPU's host thread descheduled,
and a tick taken that late bills the gap. A gap that covers the crossing moves
the stop out by its length; the guest cannot see it before it ends, and a
CPU-time deadline armed at the limit would fire late by the same gap. In the
40 stops measured at CPU pressure about 50%, the tick that saw the crossing
came up to 22 ms after the previous one, and 4 of the 40 crossings were seen
more than 10 ms past the limit, so on a host that loaded the case can still
fail, and its report then shows user time past the bound with the kill's cost
in system time. A tick that finds the hart inside a kernel call returns before
the check, so time in kernel calls can delay the decision as well, and in a
multi-threaded process the other threads' user time until they take the kill
is billed as system time.

`syscall-testing` checks the bound unconditionally (`rlimit_cpu: user time
stops within max(1%, 2 x resolution) past the limit`), that the stop is not
early (user plus system time, which the limit is compared with), that the
child ends by SIGXCPU, and that the kill is billed as system time.
`--mode debug-inject` holds the kill's `force_ready` of the blocked thread for
50 ms (`--rlimit-kill-stall`) and requires the user time to stay in the bound
and the hold to show up as system time. Five runs of that case passed with the
change and failed without it, the user time then landing 52 to 55 ms past the
limit with no system time.

### Contended PRIO_INHERIT mutex wake

The contended-mutex wake probe (tests/userland/rt-latency/mutex-wake.c) times how
long a high-priority waiter blocked on a PTHREAD_PRIO_INHERIT mutex takes to
acquire it once the low-priority holder releases. The holder runs on cpu0, the
waiter on cpu1, and a controller on cpu2; each round the holder locks the mutex,
guards long enough for the waiter to block, records the rdtime counter just before
unlocking, and the waiter records its acquire time. The measured span is the pure
unlock-to-acquire handoff, so the guard is excluded. Inversion-freedom under a
competing medium thread is the separate job of pi-inversion-xfail; this probe only
times the handoff. Check: CPUS=4 scripts/qemu-regress.sh --mode mutex-wake
--keep-logs.

Validated on the reference host (CPUS=4, three runs): the contended wake is consistently in the
tens to low hundreds of microseconds, with a p99 of about 85 to 136 us across runs
and the bulk of samples between 32 and 128 us. The max is not stable run to run:
two runs stayed under 172 us while a third carried a single 50 ms sample. That
50 ms outlier is one sample in two hundred of TCG virtual-time descheduling, the
same inflation the wake-jitter and interrupt-wake rows carry, not mutex-path
latency, which is why no budget-ns ceiling is asserted. The durable result is the
measured mechanism and the sub-200 us p99; the block below records the run that
carried the TCG tail so the max reflects it. This measured artifact replaces the
former bare under-100-us prose row.

```rt-budget
class: contended prio_inherit mutex wake
command: CPUS=4 scripts/qemu-regress.sh --mode mutex-wake --keep-logs
config-hash: sha256:ffde302842cea1f7277b37074d19ed0a1804936835469c2ccb2928e23c80eac3
target: qemu-system-riscv64 8.2.2 virt, 4 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: f612b3d131a6e193d2daa7619436dc054376485e
samples: 200
max-ns: 50102800
p99-ns: 135600
histogram-artifact: artifacts/rt/mutex-wake.txt
```

### Priority-inheritance boost span (trace-derived)

The mutex-wake block above measures the handoff from the waiter's side, in
wall-clock delta counters the userland probe records itself. The boost span is
the kernel's own view of the same event: how long the low-priority holder
carries the donated priority. The kernel emits a pi_boost trace event when it
raises a thread's effective priority on donation and again when it restores the
original on release; scripts/rt-trace-sched.py pairs each raise with its matching
restore for the same thread into a span, and scripts/rt-trace-budget.py turns the
pi_boost measure row into the block below. The generator is the same 200-iteration
mutex-wake workload, captured through /bin/tracelogger in windowed mode so the
sparse pi_boost events are kept while the rest of the ring is dropped. Check:
CPUS=4 scripts/qemu-regress.sh --mode tracelogger-pi --keep-logs, then read the
measure_summary,pi_boost row from the generated .sched.csv.

Validated on the reference host (CPUS=4): 326 raw pi_boost events pair into 163 spans, with a
min of 74.7 us, a p50 of 86.7 us, a p99 of 119.4 us, and a max of 120.3 us. The
span is tight, max over p50 is 1.39, which is what a donation window bounded by a
short guarded critical section should look like.

These numbers replace an earlier capture that read p50 26 ms, p99 61 ms, max
231 ms, and that explained the size as TCG virtual-time inflation of the guarded
critical section. That explanation was wrong. The ring stamped each event with
`clock_cycles()`, which reads the RISC-V CYCLE counter, while the consumer scaled
the delta by `qtime->cycles_per_sec`, which is the TIME counter's rate. Under
QEMU the cycle CSR is host-derived (the host TSC on an x86 validation host), so
the conversion inflated every ring-derived duration by the ratio between the two,
about 300 on the reference host. The ring now stamps with `cpu_clock_ticks()` (rdtime), which
is the counter `cycles_per_sec` actually describes. No budget-ns ceiling is
asserted yet; the durable result is that boost and restore are correctly paired
per thread from the trace stream, and the window is now reported in real
nanoseconds rather than host-TSC counts mislabelled as such.

```rt-budget
class: prio_inherit boost-to-restore span
command: CPUS=4 scripts/qemu-regress.sh --mode tracelogger-pi --keep-logs (rt-trace-sched.py pi_boost row)
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 4 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the time-CSR correction in this change
samples: 163
max-ns: 120300
p99-ns: 119400
histogram-artifact: artifacts/rt/pi-boost.txt
```

### Per-kernel-call kernel-side cost (trace-derived)

Every other block here measures a mechanism: an IPC round trip, a mutex wake, a
boost span, an IRQ-to-IST dispatch, a non-preemptible window per lock class.
None of them answers "what did the kernel itself spend on this call", so a slow
`MsgSend` could not be split into kernel work versus receiver latency. These
blocks close that: one row per kernel call number, naming the kernel-side cost of
that call.

Mechanism. The RISC-V trap dispatcher brackets `ksys_call_table[num]()` with the
time CSR and hands the delta to `trace_emit_kcall`, which emits one KER_CALL-class
exit event carrying the tick count as its payload. Measuring in the dispatcher
rather than pairing two ring timestamps keeps the cost event's own lock and buffer
write outside the measured window, and makes each event a complete sample, so the
consumer does not care that the ring is only per-buffer ordered. The hooks compile
to nothing without `CONFIG_INSTRUMENTATION`, and with it they cost one array load
until kcall tracing is enabled through the existing `ksys_call_masks` control
surface. `scripts/rt-trace-sched.py` turns the events into
`measure_summary,kcall_<name>` rows and `scripts/rt-trace-budget.py` turns those
into the blocks below, the same two-stage pipeline that produces the `pi_boost`
row. Check: `CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --keep-logs
--timeout 240`, then read `<log>.rt-budget.md`.

The capture must enable only the kernel-call exit class, which is what the
`tracelogger-kcall` mode does and what separates it from the plain `tracelogger`
mode. Under `RTMUX_TRACE_ADDALLCLASSES` the message handlers emit COMM and
thread-state ring events inside the measured window (`_TRACE_COMM_EMIT_SMSG`,
`_TRACE_TH_EMIT_STATE` and `_TRACE_COMM_EMIT_REPLY` in `kernel/ipc/fastmsg.c`,
plus `mark_running()` inside `block()`), each taking the trace state and buffer
spinlocks, and the `msg_*` rows then measure the ring as much as the handler.
Measured on the same host and workload, moving to kcall-only tracing cut the
`msg_*` p50s by 18 to 23 percent (`msg_replyv` 11.6 to 9.1 us, `msg_receivev`
11.8 to 9.7 us, `msg_sendv` 43.7 to 33.8 us) and left `dbgprint` unchanged at
about 226 us, which is the control: it emits no COMM events, so the delta is the
handlers' own instrumentation and not host load.

TCB delta. In a production (non-`CONFIG_INSTRUMENTATION`) build the kcall hooks
add no reference at all: the trap dispatcher emits no timer read (`objdump -d` on
the production `trap-handler.o` finds none) and the bracketing locals optimize
away. `cpu_clock_ticks` itself is an 8-byte leaf, but it is not unreferenced --
the same change moved five production callers onto it from `clock_cycles()`
(`nm` shows `U cpu_clock_ticks` in `object/core.o`, `sync/rcu.o` and
`thread/lifecycle.o`), which is a counter correction, not hook overhead. No new
kernel object, no new syscall, no new user-visible surface. Rollback is deleting
the two hooks and these blocks.

What the span covers. Kernel-side work only. The handler returns before
`kernel_exit()` performs any context switch, so a blocking call's peer-wait time
is excluded by construction: `block()` marks state and returns, and the register
switch happens at trap exit. Trap entry and exit assembly are outside the window.
A handler that leaves through `kernel_exit()` instead of returning (the xfer
fault paths, the teardown path) emits no event at all, which loses samples but
never produces a wrong one. Interrupts are off for the whole window unless the
handler itself re-enables them, which under this capture nothing does.

SMP invariant. The span is opened and closed on one hart with no intervening
`__kernel_restore`, and the event is self-contained, so no cross-hart ordering
rule is introduced and no pairing across CPUs is attempted. The event carries pid
and tid+1 for attribution only. The mask read that arms the span is an unlocked
load of a naturally-aligned word, matching existing `_TRACE_CHK_ENTRY` practice;
arming mid-call is suppressed by the zero-start test and disarming mid-call is
handled inside `add_trace_event`.

Restart and blocking accounting. One sample is one ecall execution, not one
logical kernel call. `KCALL_RESTART` rewinds the user PC by `KSYS_ENTRY_SIZE` so a
preempted call re-enters as a fresh trap, and a logical call that restarts N times
contributes N samples. A blocking call is split rather than restarted: `MsgSendv`
returns after `block()` marks state and the wake resumes through
`__kernel_restore` without re-entering the dispatcher, so the reply-side kernel
work is charged to the server's `msg_replyv` and never to the client's
`msg_sendv`. These rows are therefore a per-ecall-execution cost and are not a
WCET; no block below may be cited as one. This capture shows nothing inconsistent
with zero restarts: 24863 `dbgprint` calls and a 24868/24872/24874
`msg_sendv`/`msg_receivev`/`msg_replyv` ratio is the expected 1:1:1 shape with no
surplus chunks. Equal counts are consistent with no restarts rather than proof of
it, and say nothing about calls outside that path. The multi-chunk case stays an
accounting rule read off the `KCALL_RESTART` sites (13 direct uses plus 17
`KSYS_PREEMPT`/`KEXT_PREEMPT` expansions); a workload that preempts a long kernel
call is the revisit trigger for reporting a summed per-logical-call number.

Validated on the reference host (CPUS=8, `--mode tracelogger-kcall`, 99643 trace events, of
which only control-class and KER_CALL-class are present). Relative ranking is the
durable result and it is informative: `msg_replyv` and `msg_receivev` sit at about
9 us p50, `msg_sendv` at about 34 us, and `dbgprint` at about 224 us, twenty-five
times the reply cost, because it drives the serial console synchronously inside
the kernel call. That is exactly the attribution the mechanism blocks could not
give. The p50s reproduce across runs (three captures gave 9.1 / 9.7 / 33.8 /
225.8, 9.1 / 9.7 / 34.2 / 226.6 and 9.1 / 9.4 / 34.4 / 224.0 us for the same four
calls); the max values do not, which is the expected
TCG behavior. Absolute values are not a claim: they are TCG under host
descheduling, and
the time CSR base on QEMU virt is 10 MHz, so every figure is quantized to 100 ns.
FU740 mtime runs at 1 MHz, one tick per microsecond, so the promised hardware
measurement can rank the calls and pin down `dbgprint` but cannot give a
meaningful absolute for a sub-10-microsecond call; that needs a finer time source
than mtime. No `budget-ns` ceiling is asserted. Call coverage is whatever the
drainer self-test exercises, listed in the artifact; only the three `msg_*` rows
and `dbgprint` carry a sample count worth a distribution, and the rest are boot
residue kept for coverage rather than for their percentiles.

```rt-budget
class: kcall-msg_replyv
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 24874
max-ns: 737300
p99-ns: 29000
histogram-artifact: artifacts/rt/kcall-cost.txt
```

```rt-budget
class: kcall-msg_receivev
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 24872
max-ns: 232500
p99-ns: 18000
histogram-artifact: artifacts/rt/kcall-cost.txt
```

```rt-budget
class: kcall-msg_sendv
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 24868
max-ns: 611800
p99-ns: 53100
histogram-artifact: artifacts/rt/kcall-cost.txt
```

```rt-budget
class: kcall-dbgprint
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 24863
max-ns: 1112300
p99-ns: 377400
histogram-artifact: artifacts/rt/kcall-cost.txt
```

```rt-budget
class: kcall-trace_event
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 6
max-ns: 506700
p99-ns: 506700
histogram-artifact: artifacts/rt/kcall-cost.txt
```

```rt-budget
class: kcall-timer_timeout
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 7
max-ns: 96300
p99-ns: 96300
histogram-artifact: artifacts/rt/kcall-cost.txt
```

```rt-budget
class: kcall-sync_mutex_unlock
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 2
max-ns: 44000
p99-ns: 44000
histogram-artifact: artifacts/rt/kcall-cost.txt
```

```rt-budget
class: kcall-sync_mutex_lock
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 2
max-ns: 16500
p99-ns: 16500
histogram-artifact: artifacts/rt/kcall-cost.txt
```

```rt-budget
class: kcall-msg_sendvnc
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 1
max-ns: 73200
p99-ns: 73200
histogram-artifact: artifacts/rt/kcall-cost.txt
```

```rt-budget
class: kcall-priv
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 2
max-ns: 3300
p99-ns: 3300
histogram-artifact: artifacts/rt/kcall-cost.txt
```

```rt-budget
class: kcall-sync_create
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 1
max-ns: 6500
p99-ns: 6500
histogram-artifact: artifacts/rt/kcall-cost.txt
```

```rt-budget
class: kcall-clock_time
command: CPUS=8 scripts/qemu-regress.sh --mode tracelogger-kcall --timeout 240 --keep-logs
config-hash: sha256:e2b690eef747ce74d9f06832942e66f5fea945aaa861eab655a57250a8b135ed
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: ddf75e3d plus the kcall cost hooks in this change
samples: 1
max-ns: 5400
p99-ns: 5400
histogram-artifact: artifacts/rt/kcall-cost.txt
```

### Uncontended mutex lock/unlock

The uncontended-mutex probe (tests/userland/rt-latency/mutex-uncontended.c) times a
lock-then-unlock pair with no other thread contending, from a single SCHED_FIFO
thread pinned to cpu0, for the two uncontended paths. The default path is a lockless
userland compare-and-swap of the owner word that never enters the kernel, so it is
faster than the rdtime counter resolves and is timed in batches of 128 pairs divided
back to a per-pair cost. The PRIO_PROTECT ceiling path enters the kernel even when
uncontended (it applies and restores the ceiling boost), so it exercises the
ksys_sync_mutex_lock fast path and is timed one pair per sample. Check: CPUS=4
scripts/qemu-regress.sh --mode mutex-uncontended --keep-logs.

Validated on the reference host (CPUS=4, three runs): the default userland path is a stable few
hundred nanoseconds per pair (p99 about 400 to 640 ns, every sample between 256 and
1024 ns), confirming the common uncontended lock stays in userland and well under the
former 5 us target. The PRIO_PROTECT kernel path is about 8 to 16 us per pair with a
p99 near 24 to 27 us and a tail to about 37 us; that is two kernel round trips (lock
with ceiling boost, unlock with restore) under TCG virtual-time emulation, not
hardware syscall latency, so no budget-ns ceiling is asserted. The two blocks below
record one run and replace the former bare under-5-us prose row.

```rt-budget
class: uncontended default mutex lock/unlock
command: CPUS=4 scripts/qemu-regress.sh --mode mutex-uncontended --keep-logs
config-hash: sha256:ffde302842cea1f7277b37074d19ed0a1804936835469c2ccb2928e23c80eac3
target: qemu-system-riscv64 8.2.2 virt, 4 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 60d9cd58e4d8d03565cbca728fbc6bee33c63cb5
samples: 1000
max-ns: 780
p99-ns: 641
histogram-artifact: artifacts/rt/mutex-uncontended.txt
```

```rt-budget
class: uncontended prio_protect mutex lock/unlock
command: CPUS=4 scripts/qemu-regress.sh --mode mutex-uncontended --keep-logs
config-hash: sha256:ffde302842cea1f7277b37074d19ed0a1804936835469c2ccb2928e23c80eac3
target: qemu-system-riscv64 8.2.2 virt, 4 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 60d9cd58e4d8d03565cbca728fbc6bee33c63cb5
samples: 1000
max-ns: 36700
p99-ns: 25900
histogram-artifact: artifacts/rt/mutex-uncontended.txt
```

### Thread-specific data

`pthread_setspecific` on a slot the thread already has and
`pthread_getspecific` take no lock: each key index carries a 64-bit generation,
odd while a key lives there and advanced at create and at delete (`_key_gen`),
and a thread's slot keeps the generation its value was stored under, in the
same block as its values (`tls->__keydata`). A value whose generation is not
the key's reads as NULL and reaches no destructor, so `pthread_key_delete`
publishes the dead generation in O(1) and visits no thread; an index whose
generation would wrap is retired. `pthread_key_create` and `pthread_key_delete`
still take the process-wide `_key_mutex`, and so does `pthread_exit`, once for
each non-empty slot of its own still of its key's generation, to pair it with
the key's destructor (an older value is dropped without the lock); it never
holds the lock across the destructor. A thread's first store beyond its slots
takes `keymutex` to grow its block. Before, every store took `_key_mutex`, and
a delete walked the slots of every thread that had used TSD under both locks,
so a realtime thread storing its own slot could wait behind O(threads) work.
Check: the syscall-testing cases "TSD fast path" (10 000 set and get pairs with
1 and with 64 TSD users, against a thread creating and deleting keys, take
neither lock; the last delete of 64 keys visits no thread slot) and "TSD key
reuse" (a value of a deleted key never reaches a key created at its index).

### Memory-pressure OOM policy: admission failure, no reclaim

RTMux resolves memory pressure by refusing the new allocation, never by picking
a victim. Physical memory is backed eagerly at allocation time (there is no
demand-paging handler; a user fault against an unbacked page is fatal), nothing
pages out, swaps, or reclaims a live process's memory, and there is no OOM
killer. So under pressure the physical quantum allocator is exhausted, pa_alloc()
returns NULL, the roottask memory path returns a clean ENOMEM to the requesting
thread, and every already-admitted process, in particular the protected classes
(realtime driver/IST processes, critical servers), keeps its full working set.
Protected classes are safe by construction rather than by a tunable priority
comparison: nothing is ever reclaimed, so nothing can be victimized. The full
policy, including the per-process RLIMIT_AS and RLIMIT_DATA caps checked at map
time and the gap left by their RLIM_INFINITY defaults, is in
docs/oom-admission-policy.md.

The memory-growth bound this implies: a realtime process's resident set is
monotonic and owned. Once it has allocated and touched its working set, that
memory cannot shrink under external pressure, so its worst-case resident-memory
budget is exactly what it allocated up front, with zero variance from other
processes' allocation behavior. The bound holds only if the realtime process
allocates before its deadline-sensitive phase; a lazy allocation during the
critical phase is exposed to ENOMEM, which is a program bug under this policy.

Finding (local, qemu-system-riscv64 virt, 8 vCPU, 256M, TCG, full rt-check run):
tests/userland/rt-latency/mem-pressure.c drove a background hog to MAP_FAILED
after mapping and touching 226,492,416 bytes (about 216 MiB) of anonymous
memory, with no crash on the admission-failure path. Throughout the pressure and
at its peak the SCHED_FIFO realtime thread's 64 KiB canary stayed intact (no
reclaim of protected memory) and its periodic loop ran all its iterations (no
starvation). The realtime wake deviation is reported but not gated: under TCG the
absolute value is inflated by host descheduling of vCPU threads, the same caveat
as every other block here.

```rt-budget
class: memory-pressure admission failure (no victim reclaim)
command: make check-rt (guest: mem-pressure, final stage)
config-hash: sha256:16bcbe77b4638664c34e855848a6cd21f8b2185b21b48b49987387e1cb5b2cb3
target: qemu-system-riscv64 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-TLB-SFENCE
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: bde73066987e21953ac38a90a8ca61b9f35fbfad
samples: 4000
max-ns: 30209000
p99-ns: 30209000
histogram-artifact: artifacts/rt/mem-pressure-qemu-virt.txt
```

The block carries no `budget-ns`: the realtime deviation is characterization,
not a gated ceiling, for the TCG reason above. The gated facts are structural
and asserted by the probe's exit status: hog reaches ENOMEM without a crash,
canary intact at peak pressure, realtime loop not starved.

### Allocator backing requests and the allocator lock

libc's malloc (lib/libc/alloc/malloc-core.c) cuts small blocks from chunks of
32, 64 and 128 KiB, then of 256 KiB each, so one request for backing store
(`__crt_morecore`, an mmap to the memory server with the default backing)
serves many allocations, and it drops the allocator lock while the request is
out, so a thread waiting for memory never makes the others wait for the lock.
`__rtmux_mallocstats_morecore()` counts the requests, mapped blocks included.

The malloc phase of `lock-rank-stress` (tests/userland/lock-rank-stress/malloc.c)
gates both. Four threads each hold 2048 blocks of 16 to 2048 bytes (8192 in
all, about 8.4 MB of bucket space if every thread held its peak at once, so 32
chunks) and free them; the backing requests they cause must stay at or below
8192 / K. The program replaces libc's `__crt_morecore` and `__crt_lesscore`,
and each call first has a helper thread free a block, which takes the
allocator lock and needs no backing, within 2 s; a caller holding the lock
across the request fails the run. Eight mapped blocks must be one map and one unmap each.

The first measurement found the lock drop costing memory. Threads that found
the pool short at once each mapped a chunk; the first to get the lock back used
its own and the others' were cut into class blocks, which made each one a
single block of the 256 KiB class that no small request splits. With one hart,
where every thread blocks in the mmap and the next runs into the same refill,
the workload took 64 to 104 requests over 8 runs (CPUS=1); with eight harts 18
to 32 over 28 runs. A chunk that loses the race is now kept whole for the next
refill, which takes it before asking for another, so a race costs at most one
idle chunk per other thread. After it: 28 to 33 requests over 12 runs with
CPUS=1 and 18 to 19 over 12 runs with CPUS=8. The host test
(tests/host/test-malloc-stats.c) forces the race with a slowed backing store:
2 MiB of 2 KiB blocks from four threads takes 21 to 27 chunks before and stays
within the 12 it allows after.

K = 192 puts the bound at 42: above the largest count measured (33) and above
what the workload can need with every block held at once (32 chunks, three more
for the small first ones, a short tail, and an idle chunk for each of the other
three threads), and below the smallest count measured before the fix (64). Two
deliberate regressions fail it:
refill keeping the lock across `__crt_morecore` gives `held=1` on the first
request, and 4 KiB chunks give 1890 requests.

```rt-budget
class: malloc backing requests per 8192 small allocations, 4 threads, 1 hart
unit: count
command: CPUS=1 scripts/qemu-regress.sh --mode smp-invariants --keep-logs (lock-rank-stress 100, malloc phase)
config-hash: sha256:29eaee3b4f26cc5ec7e3dd492b740af217336c58b4cfa048c32abbfb94687004
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 256M, TCG
platform: qemu-only PB-TLB-SFENCE
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fa3f1b-dirty
samples: 12
max-count: 33
p99-count: 33
budget-count: 42
histogram-artifact: build/lkl-logs/smp-invariants-1.log
```

```rt-budget
class: malloc backing requests per 8192 small allocations, 4 threads, 8 harts
unit: count
command: make check-smp-invariants (guest: lock-rank-stress 100, malloc phase)
config-hash: sha256:29eaee3b4f26cc5ec7e3dd492b740af217336c58b4cfa048c32abbfb94687004
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TLB-SFENCE
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fa3f1b-dirty
samples: 12
max-count: 19
p99-count: 19
budget-count: 42
histogram-artifact: build/lkl-logs/smp-invariants-1.log
```

### Fence in the Blocking Path (kill and cancel recheck)

Every switch away from a blocking thread runs one full fence (`cpu_smp_mb()` in
`block_recheck_arm()`, `kernel/sched/dispatch.c`) and two flag loads, and every
kernel call tests one bit at entry. The fence cannot be skipped when the flags
read clear: it is what orders this hart's displacement store before the flag
loads, against a requester that stores its flag and then reads the displacement
(docs/smp-contract.md, kill or cancel of a blocking thread). Testing the flags
first would reopen the lost request.

Cost: not measurable on the reference setup. The kernel with the recheck and
the same tree with that commit reverted were run in pairs at the same time on
the same host (QEMU 11 TCG, 1 vCPU, `/proc/pressure/cpu` some avg10 between
0.00 and 2.6 at the start of each run), `scripts/qemu-regress.sh --mode
ipc-roundtrip`, 14 runs with the recheck and 12 without, in two batches:

| p99 (ns), median of runs [min..max] | with recheck | reverted |
| --- | --- | --- |
| empty round trip, batch 1 (6+6) | 285000 [240300..368800] | 292650 [208000..359500] |
| empty round trip, batch 2 (8+6) | 309550 [225900..371000] | 300750 [250400..450900] |
| iov-send, 1 entry, batch 1 | 229500 [159100..243300] | 177450 [129400..226800] |
| iov-send, 1 entry, batch 2 | 209350 [159300..243000] | 195050 [168800..218600] |
| iov-send, 32 entries, batch 1 | 258950 [187700..288600] | 200550 [144500..283700] |
| iov-send, 32 entries, batch 2 | 225150 [170100..273300] | 262400 [154800..275800] |

The sign changes between batches and the run-to-run spread of one kernel is
about 30%, far above anything a fence can cost (tens of nanoseconds against a
round trip of 150 to 300 microseconds under TCG). Three paired `rt-check` runs
show the same: rt-latency p99 549000, 613400, 400700 ns with the recheck and
771400, 413300, 434100 ns without. Real hardware needs its own figure; TCG
executes a fence as a host barrier and says little about a U74.

### Native IPC MsgSend Round Trip

Cross-process MsgSend/MsgReceive/MsgReply round-trip baseline per payload and
cap-transfer class, measured by tests/userland/rt-latency/ipc-roundtrip.c. The
probe spawns a child that runs a timed send loop against a parent echo server in
a separate address space, so the address-space switch and copy the IPC path pays
are on the measured path. It reads the RISC-V time counter (rdtime) directly,
which the kernel now exposes to user mode via scounteren in
arch/riscv/startup/init-cpu.c; the software CLOCK_MONOTONIC is a per-tick counter
and cannot resolve a sub-tick round trip. rdtime is a single mtime source shared
by all harts, so the delta stays valid when the measuring thread migrates,
unlike the per-hart rdcycle.

Exposing rdtime and rdcycle to user mode is a deliberate, documented timing side
channel. It is the standard Linux default and is accepted here for measurement;
see the Spectre stance note in docs/smp-contract.md for the related discussion.

Scope honesty: these are reference-host QEMU numbers, per the Standing-Gate rule that
local QEMU is invalid for claim-grade latency rows. They are inflated by TCG
emulation cost, dominated by the whole-TLB sfence.vma the cross-address-space
path performs on each rendezvous, which forces TCG to retranslate. Real hardware
is faster; this is the before number that an IPC fast-path change measures
against in the same environment, not a hardware latency claim. The cap-transfer
rows use eight measured samples (plus two warmups) so the 1+2+3+4 transfer
classes fit the current 128-slot endpoint-cap table without adding benchmark-only
revoke machinery.

No `budget-ns` ceiling is asserted for these QEMU characterization rows. A future
IPC fast-path patch must rerun the same command on the reference host and either stay within
25% of the p99/max row for the touched class or document the regression and its
budget tradeoff here.

```rt-budget
class: native IPC MsgSend round trip, empty payload
command: scripts/qemu-regress.sh --mode ipc-roundtrip --timeout 180 --keep-logs (guest: /bin/ipc-roundtrip 500, empty class)
config-hash: sha256:69c3c9d942ef057b61ba19da648d72d45d6cf014b566cb1339f99d7be5150908
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 256M, TCG
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: e3e56db9+ipc-roundtrip-cap-budget
samples: 500
min-ns: 55000
avg-ns: 57900
p99-ns: 93300
max-ns: 102000
histogram-artifact: /tmp/rtmux-ipc-budget/build/lkl-logs/ipc-roundtrip-1.log
```

```rt-budget
class: native IPC MsgSend round trip, small payload 128 B
command: scripts/qemu-regress.sh --mode ipc-roundtrip --timeout 180 --keep-logs (guest: /bin/ipc-roundtrip 500, small class)
config-hash: sha256:69c3c9d942ef057b61ba19da648d72d45d6cf014b566cb1339f99d7be5150908
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 256M, TCG
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: e3e56db9+ipc-roundtrip-cap-budget
samples: 500
min-ns: 60400
avg-ns: 63400
p99-ns: 93200
max-ns: 104600
histogram-artifact: /tmp/rtmux-ipc-budget/build/lkl-logs/ipc-roundtrip-1.log
```

```rt-budget
class: native IPC MsgSend round trip, page payload 4096 B
command: scripts/qemu-regress.sh --mode ipc-roundtrip --timeout 180 --keep-logs (guest: /bin/ipc-roundtrip 500, page class)
config-hash: sha256:69c3c9d942ef057b61ba19da648d72d45d6cf014b566cb1339f99d7be5150908
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 256M, TCG
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: e3e56db9+ipc-roundtrip-cap-budget
samples: 500
min-ns: 110700
avg-ns: 115500
p99-ns: 142800
max-ns: 154100
histogram-artifact: /tmp/rtmux-ipc-budget/build/lkl-logs/ipc-roundtrip-1.log
```

```rt-budget
class: native IPC MsgSend cap transfer, 1 cap
command: scripts/qemu-regress.sh --mode ipc-roundtrip --timeout 180 --keep-logs (guest: /bin/ipc-roundtrip 500, cap1 class)
config-hash: sha256:69c3c9d942ef057b61ba19da648d72d45d6cf014b566cb1339f99d7be5150908
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 256M, TCG
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: e3e56db9+ipc-roundtrip-cap-budget
samples: 8
min-ns: 62700
avg-ns: 63000
p99-ns: 63300
max-ns: 63600
histogram-artifact: /tmp/rtmux-ipc-budget/build/lkl-logs/ipc-roundtrip-1.log
```

```rt-budget
class: native IPC MsgSend cap transfer, 2 caps
command: scripts/qemu-regress.sh --mode ipc-roundtrip --timeout 180 --keep-logs (guest: /bin/ipc-roundtrip 500, cap2 class)
config-hash: sha256:69c3c9d942ef057b61ba19da648d72d45d6cf014b566cb1339f99d7be5150908
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 256M, TCG
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: e3e56db9+ipc-roundtrip-cap-budget
samples: 8
min-ns: 64100
avg-ns: 67800
p99-ns: 72200
max-ns: 85200
histogram-artifact: /tmp/rtmux-ipc-budget/build/lkl-logs/ipc-roundtrip-1.log
```

```rt-budget
class: native IPC MsgSend cap transfer, 3 caps
command: scripts/qemu-regress.sh --mode ipc-roundtrip --timeout 180 --keep-logs (guest: /bin/ipc-roundtrip 500, cap3 class)
config-hash: sha256:69c3c9d942ef057b61ba19da648d72d45d6cf014b566cb1339f99d7be5150908
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 256M, TCG
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: e3e56db9+ipc-roundtrip-cap-budget
samples: 8
min-ns: 65500
avg-ns: 69900
p99-ns: 74400
max-ns: 90500
histogram-artifact: /tmp/rtmux-ipc-budget/build/lkl-logs/ipc-roundtrip-1.log
```

```rt-budget
class: native IPC MsgSend cap transfer, 4 caps
command: scripts/qemu-regress.sh --mode ipc-roundtrip --timeout 180 --keep-logs (guest: /bin/ipc-roundtrip 500, cap4 class)
config-hash: sha256:69c3c9d942ef057b61ba19da648d72d45d6cf014b566cb1339f99d7be5150908
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 256M, TCG
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: e3e56db9+ipc-roundtrip-cap-budget
samples: 8
min-ns: 67900
avg-ns: 74100
p99-ns: 88600
max-ns: 92900
histogram-artifact: /tmp/rtmux-ipc-budget/build/lkl-logs/ipc-roundtrip-1.log
```

### High-priority IPC round trip under a low-priority backlog

The round-trip blocks above are single client-server (uncontended). A hard-RT IPC
claim also needs the high-priority client's round trip bounded when a low-priority
pool is backlogged on the same endpoint. The receive is priority ordered by
construction: the kernel enqueues blocked senders on a pril (priority list) send
queue in kernel/ipc/message-core.c, so a high-priority sender is dequeued ahead of
the low-priority backlog rather than behind it. The probe
(tests/userland/rt-latency/ipc-contention.c) corroborates that: a server on cpu1
echoes, a pool of sixteen low-priority clients on cpu2 hammers it, and a
high-priority client on cpu3 times its own round trip with the backlog idle and
then hammering. Check: CPUS=8 scripts/qemu-regress.sh --mode ipc-contention
--timeout 180 --keep-logs.

Validated on the reference host (CPUS=8): the contended high-priority round trip is 310.5 us
p99 / 348.8 us max while the low pool completes 1719 sends, so the
high-priority client is not pushed behind the sixteen-client backlog. The
absolute numbers are TCG cross-hart descheduling artifacts, not hardware latency,
so they are reported and not gated on a ratio; the only gated check is that a
real backlog formed. A counterintuitive detail confirms the emulation effect:
the idle-backlog phase can read about 50 ms per round trip, worse than the
contended phase, because with the pool idle the server hart goes to sleep between
messages and pays a large TCG wake-from-idle penalty, whereas the hammering pool
keeps the server hart hot. The durable proof of ordering is the pril send queue;
this block records the contended measurement.

```rt-budget
class: high-priority IPC round trip under low-priority backlog
command: CPUS=8 scripts/qemu-regress.sh --mode ipc-contention --timeout 180 --keep-logs
config-hash: sha256:69c3c9d942ef057b61ba19da648d72d45d6cf014b566cb1339f99d7be5150908
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: e3e56db9+ipc-roundtrip-cap-budget
samples: 200
max-ns: 348800
p99-ns: 310500
low-pool-sends: 1719
histogram-artifact: /tmp/rtmux-ipc-budget/build/lkl-logs/ipc-contention-1.log
```

### Long sends completed by the msg copier

A long send left queued beside a parked receiver once a claim ended without a
delivery is copied by the msg copier (`msg_copy_*` in `kernel/ipc/fastmsg.c`,
the roottask thread started in `servers/roottask/sys/main.c`). Its work is
split so that no step adds an unbounded non-preemptible window:

- Payload: one `xfermsg_bounded` step per copier kernel call, with no spinlock
  held (the go/no-go check takes and drops the channel lock before it), the
  same `XFER_BUDGET_US` budget and per-piece preemption check as the receive
  path; the step's `KCALL_RESTART` is the copier's preemption point.
- Queue: `msg_copy_slock` (a leaf) is held for O(1) work: priority buckets with
  a four-word nonempty map (a job a wake waits on goes ahead of the payload work
  in its bucket), the copier's loan word.
- Finish: in the call whose step ends the copy, the `_msg_info` write, the
  capability header peek, install and write-back (at most 64 iov entries a
  side, as on the receive path) and the commit window under the channel lock.
- Priority: the copier's own priority is 1; its jobs lend it the higher of each
  job's endpoint priorities (followed through `prio_apply`), so a copy runs as
  its endpoints would and is preempted by anything more urgent at its step
  boundaries. A wake deferred to a job's claim is served before the payload
  steps of jobs no more urgent than it.
- Not bounded by this path: a job that is given up (a deferred wake, a fault,
  a refused capability) runs the claim-release tail every claimer runs: a
  rematch of the channel (the matcher's queue walks under the channel lock)
  and, for a sender ended by the wake, a possible grace period when that frees
  its connection. One copier serves the system, so concurrent long matched
  copies are serialized by priority, taking turns a step at a time.

No measurement block is recorded for this path: the rt-abuse lane is the
regression check that it adds no deadline misses, and on the loaded reference
host its maxima moved by more between runs of one tree than between the trees
with and without the copier.

### Matcher scan with 64 parked receivers and 64 queued senders

The fixture parks 64 notification-only receivers on one channel, 32 with a
message-info buffer. They cannot accept the 63 ordinary one-byte sends
queued on that channel. In each of 32 rounds, the controller queues the 64th
send, triggering one scan, then its 20 ms send timeout removes it. At the measured revision each scan
walked the receive queue once and the send queue twice. With origin info stored
in forwarded notifications, both halves of this fixture now share one receiver
class and require one send-queue walk.

The probe reads the time CSR immediately before `match_pick_locked` and on
its `MATCH_STOP` return while holding `chp->lock`. After the second read it
checks both queue lengths, endpoint states, claim flags, connections and
receiver classes under the lock. It logs the sample after unlocking.
At 10 MHz the 32 qualified scans had a minimum of 9,200 ns, a nearest-rank
p50 of 17,500 ns and a p99 and maximum of 19,600 ns. These timings cover a
single no-pair scan at the stated depths on one QEMU hart. Successful
deliveries take other paths, and the outer matcher loop is `peer_dependent`.

The samples were taken on build 9, a development revision that the published
history does not hold. The commit named below carries the same change, but its
tree differs from the measured one, in the kernel too, so a run there repeats
the fixture and the verifier, not the archived timings.

From the checkpoint root, verify the archived samples and create a disposable
tree at the commit that carries the measured change. The original run used xPack riscv-none-elf-gcc
15.2.0. The patch includes the kernel probe, guest fixture and build wiring.
The instrumented lane enables `CONFIG_INSTRUMENTATION=y`.

```sh
evidence="$PWD/tests/rt-budgets"
python3 "$evidence/matcher-pass.py" "$evidence/matcher-pass-samples.txt"
work=$(mktemp -d)
git clone --quiet --no-checkout . "$work"
cd "$work"
git checkout --quiet --detach 7478b005ae62e1cc1bea5449c5500d8db9a0b768
git apply "$evidence/matcher-pass.patch"
make defconfig
CPUS=1 scripts/qemu-regress.sh --mode rt-check-instr --timeout 900 --keep-logs
```

Verify the saved guest log from the same directory, independently of the lane exit status.

```sh
python3 "$evidence/matcher-pass.py" build/lkl-logs/rt-check-instr-1.log
```

The recorded guest completed the matcher fixture, then reported
`ipc-roundtrip: iov-steps FAIL` later in the same log. On the control kernel
at the same revision, the identical fixture initramfs also printed
`matcher-pass: rounds=32 PASS`, but the verifier rejected the log with zero
qualified samples.

```rt-budget
class: matcher no-pair scan, 64 notification receivers and 64 buffered senders
command: CPUS=1 scripts/qemu-regress.sh --mode rt-check-instr --timeout 900 --keep-logs
config-hash: sha256:e5ed68c8be86530e33198a242ec7f41eddf64b167dea5586da0f192765e084fa
target: qemu-system-riscv64 11.0.0 virt, 1 vCPU, 1280M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default), OpenSBI v1.7
kernel-git-sha: build 9 plus measurement-only fastmsg instrumentation
samples: 32
max-ns: 19600
p99-ns: 19600
histogram-artifact: tests/rt-budgets/matcher-pass-samples.txt
```

### LKL Path (Non-Realtime)

The LKL client request path is declared non-realtime; see `docs/lkl-domain.md`
"Realtime Scope".  The `LKL request round trip` summary budget (2 ms) is a
common-case throughput/latency target, not an RT guarantee: each server has one
LKL admission slot, serviced by a bounded two-thread dispatch pool.  The active
thread runs a request — including any blocking LKL syscall (`pread64`, `fsync`,
`poll`) — to completion while the spare receiver returns `EAGAIN` for overflow
instead of allowing silent queue growth.  IPC still boosts the active worker to
the waiting client's priority per message, but that cannot preempt an in-flight
handler.  The `under-load native wake` blocks below therefore measure how much a
*native* RT wake is perturbed by concurrent LKL load (non-interference of the
native path), not an RT budget for the LKL client path itself.

Re-measured on the per-personality servers.  The trimmed LKL
archives (lkl-fsd net-off, lkl-netd ext4-off; see `docs/lkl-domain.md`) run
against the *same* RTMux kernel and `.config` (`config-hash` `sha256:230f…`
unchanged — the trim touched only userland servers, build glue, and the LKL
archive, no kernel code).  A single reference-host run per mode still exceeds the 2 ms RT
budget: `fs-rt` max ~14.8 ms / p99 ~13.8 ms, `net-rt` max ~8.2 ms / p99 ~7.2 ms —
the same over-budget class as the combined-archive blocks below, so the footprint
trim did not bring the under-load native wake under budget.  These runs land
below the recorded combined-archive maxima (`net-rt` 35.9 ms, `fs-rt` 22.4 ms),
but a single 100-sample TCG run varies too much to attribute that drop to the
lighter servers rather than measurement noise — a controlled repeated sweep would
be needed to tell.  What is firm is that the stall mechanism lives in the shared
kernel dispatch / LKL host-op / QEMU-TCG path (unchanged here), so the `§17` CTF
export to localize dispatch vs host-op vs TCG remains the next step before any
scheduler-policy change.

Repeated scheduling-profile sweep (reference-host, CPUS=8): after bounded
request admission landed, each baseline and isolated profile passed 3/3 boots
with kept logs.  `lkl-fsd-tree` recorded `fs-rt` maxima of 24.5 / 42.1 / 22.0 ms
and isolated `lkl-fsd-tree-isolated` recorded 8.4 / 17.2 / 8.3 ms.
`lkl-netd-http` recorded `net-rt` maxima of 29.2 / 13.9 / 39.3 ms, while
isolated `lkl-netd-http-isolated` recorded 9.2 / 8.6 / 5.9 ms.  Normal request
maxima were 1.25-2.33 ms for fs and 4.52-6.98 ms for net across these runs; the
net path is still a throughput/latency target miss, not a realtime claim.
`lkl-netd-http` also ran `lkl-backpressure-test` 3/3, proving overflow returns
`EAGAIN` instead of silently extending the sender queue, and `lkl-netd-revoke`
passed 3/3 with 12.4-14.2 ms revoke samples.  Conclusion: server/runmask
isolation helps native wake non-interference, but the residual millisecond tails
are still host-op / dispatch / TCG-localization work for the §17 trace exporter,
not a scheduler policy change justified by current evidence.

Required LKL gate refresh (reference-host, CPUS=8, `41c23e48` clean archive):
`lkl-fsd-tree`, `lkl-netd-http`, and `lkl-netd-revoke` all passed after the
virtio claim-seal-map hardening.  The budget shape is unchanged: fs request
tail remains below 2 ms, while net request tail and fs/net native wake under LKL
load still miss.  The next latency work remains trace localization, not an LKL
host-op lock fix.

LKL baseline refresh after stale-handle gate promotion (reference-host, CPUS=8, `af869192`): `lkl-fsd-tree` and `lkl-netd-http` both passed.  The
normal request paths are now below the 2 ms target in this run (`fs max=1166700
ns`, `net max=1538200 ns`), and the fs native-wake row is also below 2 ms
(`fs-rt max=1903300 ns`).  The remaining miss is the default net native-wake
max tail (`net-rt max=2419200 ns`, p99 `1838500 ns`), so the latency gate stays
open for that tail rather than for the normal request path.

Traced net follow-up on the same reference-host tree: `tracelogger-lkl-netd` passed with
generated budget rows under 2 ms (`net max=1758000 ns`, `net-rt max=1530800
ns`).  The generated LKL host-op CSV had no waited host operations, and IRQ 40
reported `max_ns=1977360`.  This narrows the remaining default-mode
`net-rt` max tail to untraced scheduling/IRQ/TCG variance; no LKL host-path code
change is justified by this trace alone.

Runmask diagnostic refresh (reference-host, CPUS=8, `79e46994`): current
`lkl-netd-http-split` still misses (`net max=3596300 ns`, `net-rt max=2327000
ns`), and `lkl-netd-http-isolated` keeps normal net below target but still has a
native-wake max tail (`net max=1836500 ns`, `net-rt max=2230600 ns`).  Runmask
isolation is useful evidence but is not enough to close the remaining max-tail
gate.

Fresh default net rerun (reference-host, CPUS=8, `b3c4245b`): `lkl-netd-http`
still passes functionally and still misses only the max-tail budget samples:
normal net `max=2138700 ns` / `p99=2138700 ns`, net-rt `max=2348300 ns` /
`p99=1988600 ns`, net-rt-step `max=1788200 ns` / `p99=1554200 ns`.  The
100 us timer-jitter row stayed below the 2 ms request target (`max=1474100 ns`),
so this rerun preserves the same conclusion: the open gate is a rare default
network scheduling/IRQ/TCG tail, not a generic timer-wake failure or missing
LKL host copy evidence.

Default-topology trace diagnostic (reference-host, CPUS=8):
`tracelogger-lkl-netd-default` was the one-off default-topology diagnostic that
kept the then-current split traced gate intact while running the default
`lkl-measure net 10 trace` and `net-rt 100 trace` probes.  With
1 ms trace polling it captures enough raw windows to expose the same miss shape:
`net max=4456200 ns`, `net-rt max=4262400 ns`, `net-rt-step max=3419800 ns`.
The raw trace has 17 `net-rt` measured windows; their top scheduler-visible
states are `state_receive max=1312830000 ns` and `state_condvar max=730626000
ns`.  IRQ 40 stays below 2 ms in the generated IRQ CSV (`max=1382790 ns`), and
the LKL host-op CSV has no waited operations, so this default-topology artifact
keeps pointing away from IRQ delivery and measured LKL host waits.  Artifact:
`/tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/tracelogger-lkl-netd-default-1.log`.

Trusted-device copy evidence (reference-host, CPUS=8): the net bounce-copy
gate passed the latest default `lkl-netd-http` rerun with
`net_bounce_rx_bytes 8946` and `net_bounce_tx_bytes 4882` in
`/tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/lkl-netd-http-1.log`.  The
fs/block host-copy gate (`3144a24d`) passed `lkl-fsd-tree` with
`lkl_block_read_bytes 37888` and `lkl_block_write_bytes 45056` in
`/tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/lkl-fsd-tree-1.log`.
These rows record current copy volume for the trusted-device fallback only; no
CPU-cycle win is claimed, and the over-budget latency rows above remain
scheduler/IPC/TCG-localization work rather than evidence for zero-copy.

Hostnet final rebaseline (reference-host, CPUS=8, `71ca0956` plus
hostnet-applied LKL source `/tmp/lkl-rv64-src-hostnet7`): `lkl-netd-http`,
`lkl-netd-http --differential`, `lkl-netd-revoke`, `lkl-multi`,
`lkl-fsd-tree --differential`, `tracelogger-lkl-netd-default`, and
`tracelogger-lkl-fsd` all passed headlessly without QEMU `virtio-net-device` or
superuser filesystem mounts.  The traced default network run still shows TCG
tail variance (`net max=2655500 ns`, `net-rt max=4274900 ns`), but both
generated hostnet host-op and IRQ CSVs contain only headers, so the miss is not
attributed to waited LKL host operations or a VirtIO/MMIO IRQ path.  The split
network diagnostic meets the actual request/native-wake rows (`net max=1806000
ns`, `net-rt max=1072700 ns`, `net-rt-step max=1072700 ns`).  The traced ext4
run also meets the rows (`fs max=1768200 ns`, `fs-rt max=143700 ns`,
`fs-rt-step max=117300 ns`) with header-only host/IRQ CSVs.  The remaining
default-topology millisecond tails are scheduler/IPC/TCG analysis work for the
trace tooling, not §11 LKL hostnet or filesystem-domain work.

Traced LKL fs/net capture (reference-host, CPUS=8, `e37e13cb`): the
headless `tracelogger-lkl-fsd` and `tracelogger-lkl-netd` modes now keep a
windowed trace while running split `lkl-measure` probes.  Both modes passed with
kept logs and 16 raw begin/end markers each, so the analyzer can attribute one
largest adjacent raw trace gap per measured sample.  The analyzer reports fs
`max=2850450 ns`, fs-rt `max=14357970 ns`, net `max=15774990 ns`, and net-rt
`max=15606420 ns`; largest in-window gaps were fs <=369900 ns, fs-rt <=2249490
ns, net <=3199530 ns, and net-rt <=1830150 ns.  These short traced probes are
localization evidence rather than replacement budget rows: fs/net/rt tails still
miss budget, and the remaining work is to use the §17 CTF export to separate
guest-visible RTMux scheduler/IPC spans from QEMU-TCG idle or serialization
artifacts before changing scheduler policy.

Traced net request cleanup (reference-host, CPUS=8, private
`/tmp/rtmux-lkl-ref` replay): `lkl-measure` no longer prints per-UDP-request
diagnostics inside the traced measurement window, and the native-interference
load reuses the same fd-backed request path instead of looping through raw ICMP
open/close setup.  The traced network request row is now below the 2 ms budget
(`net max=1569300 ns`, `p99=1569300 ns`).  The native wake row still misses
(`net-rt max=5341800 ns`, `p99=5341800 ns`; step-late max `3989400 ns`), so §11
remains open for native non-interference.

Trace timestamp rollover fix (reference-host, CPUS=8, `6e43a123` clean
archive logs analyzed with the fixed host tools): `rt-trace-sched.py` and the
CTF exporter now preserve tracelogger order and unwrap 32-bit trace timestamps
instead of sorting by raw `d0`.  The previous fs trace had bogus ~4.2 s state
spans after `d0` wrapped; with unwrapped timestamps the same class of kept logs
reports fs `max=3288060 ns`, fs-rt `max=13879830 ns`, net `max=20310210 ns`,
and net-rt `max=13852770 ns`.  Largest in-window adjacent gaps are now named
events: net sample 0 is dominated by `state_running -> comm_reply` at 6091230
ns, fs-rt sample 0 by `lkl_host_exit -> comm_reply` at 2160120 ns, and later
fs-rt samples by `sys_path -> comm_reply` or LKL host enter/exit gaps below 1.6
ms.  Host-op wait summaries are still below the request budget (`lkl-netd`
`sem_down max=1220280 ns`, `mutex_lock max=304470 ns`; `lkl-fsd` `mutex_lock
max=725460 ns`), so current evidence still points away from LKL host locks and
toward RTMux scheduler/IPC/TCG correlation as the next optimization target.

Controlled repeated net-rt sweep (reference-host, CPUS=8): the single-run
entries flagged that one run varies too much to tell a systematic miss from
measurement noise, so the default lkl-netd-http net-rt native wake was re-run
seven times and its per-run lkl-measure mode=net-rt figures (100 samples each)
were aggregated. Correction: a first pass of this entry read the standalone
timer-jitter probe by mistake and wrongly reported the p99 as comfortably under
budget; the net-rt row is the lkl-measure output, and its p99 is materially
higher. Across the seven runs the net-rt p99 straddled the 2 ms budget, ranging
1676100 to 2343200 ns: six of seven landed just below 2000000 ns (with run four at
1989700 ns effectively on the line) and one run missed at 2343200 ns, and a
separately observed run spiked to p99 4288200 ns with max 5234700 ns. Per-run max
exceeded 2 ms in three of the seven runs, up to 2406800 ns. The p50 stayed near
250000 ns in every run. So the net-rt native wake is a borderline p99 miss
dominated by run-to-run variance, not a clean pass: the median is well under
budget while the p99 sits on the 2 ms line and occasionally exceeds it, and the
worst-case max still misses. This matches the over-budget net-rt tail the
single-run entries above recorded rather than overturning it; localizing the tail
needs the §17 CTF export, and a real-hardware FU740 run gives the absolute figure
free of TCG variance.

### LKL Host-Op Waits (trace-derived)

The host-op wait figures above were read out of the lkl-host CSV by hand. This
row promotes them to a generated rt-budget block so the LKL host-op wait is a
measured artifact rather than prose. When an LKL domain enters a host-side
blocking primitive it emits a host-enter trace event and a host-exit on return
(the op type rides in the event, one of page_alloc, page_free, sem_down,
mutex_lock, thread_join, timer_set_oneshot, mmap, munmap). scripts/rt-trace-lkl-host.py
pairs each enter with its exit per op type and scales the raw counter delta to
nanoseconds using the cycles_per_sec the guest prints at boot; the earlier tool
reported raw ticks in nanosecond-labeled columns, so at the 10 MHz QEMU timebase
its numbers were low by a hundredfold. scripts/rt-trace-budget.py now turns each
host-op row of that CSV into a block, and the tracelogger-lkl-fsd and
tracelogger-lkl-netd postprocess feeds it in, so the harness emits these blocks
next to the lkl-measure rows. Check: scripts/qemu-regress.sh --mode
tracelogger-lkl-fsd --timeout 360 --keep-logs, then read the measure_summary
host rows from the generated .lkl-host.csv.

Validated on the reference host (tracelogger-lkl-fsd through make check-lkl-trace, clean
pass): the fs workload waits in the LKL host mutex-lock primitive 19 times
inside the measured windows, p50 near 1 ms, p99 and max about 1.9 ms. The
magnitude tracks TCG virtual time and swings run to run (other passes measured
max between 2.2 and 5.8 ms), and the sparse capture reflects that windowed
tracing keeps only host ops that fall inside a measured fs request, so no
budget-ns ceiling is asserted. A heavier tracelogger-lkl-netd pass shows the
same mutex-lock primitive with far more samples (78) plus a sem-down wait tail
into the tens of milliseconds, confirming the host locks stay well under the
request path they serve. The durable result is that the LKL host-op wait is now
a generated, unit-correct budget row rather than a hand-read number.

```rt-budget
class: LKL host mutex_lock wait span
command: scripts/qemu-regress.sh --mode tracelogger-lkl-fsd --timeout 360 --keep-logs
config-hash: sha256:e68017f9d6e67f86d19945eaf8aedca451a62c6db9bf28a0301510b071f62027
target: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 994e98b7
samples: 19
max-ns: 1899000
p99-ns: 1899000
histogram-artifact: /home/jserv/rtmux-loop/build/lkl-logs/tracelogger-lkl-fsd-1.log.lkl-host.csv
```

Windowed state rollup (same `6e43a123` reference-host logs, re-analyzed with the
state-summary host tool): `rt-trace-sched.py` now emits
`measure_state_summary` rows that aggregate per-sample clipped thread states by
mode, `measure_event_summary` rows that count in-window event types, and
`measure_transition_summary` rows that aggregate in-window adjacent-event gaps.
It also emits `measure_client_state*` rows that keep only spans for the measured
client pid/tid when the `lkl-trace:` line carries both fields, plus one
`measure_critical` row per measured sample naming the longest clipped scheduler
state span across all visible threads, the largest adjacent transition, and the
in-window LKL-host/IPC/IRQ event counts on the same line.
When `scripts/qemu-regress.sh --mode tracelogger-lkl-{fsd,netd} --keep-logs`
passes, the harness now writes those derived artifacts next to the kept serial
log (`.sched.csv`, `.rt-budget.md`, `.lkl-host.csv`, `.irq.csv`, and `.ctf/`),
so the reference-host evidence can be archived directly instead of recreated by hand.
`make check-lkl-trace` runs both traced LKL modes with kept logs and fails if
the generated scheduler CSV lacks `measure_summary`, per-sample `measure_gap`,
`measure_client_state*`, or `measure_critical*` rows, if the generated
`rt-budget` block fails schema validation, if the LKL host-op / IRQ summaries
are absent, if the CTF metadata and stream are not materialized, or, where
babeltrace2 is installed, if babeltrace2 cannot parse the captured CTF into
events, keeping the latency-localization artifact path reproducible.  Where
babeltrace2 is installed (reference-host among them), that pass runs in the trace
postprocess for every kept tracelogger run, so the real captured CTF is
validated by the same reader Trace Compass uses, not just the synthetic exporter
unit test; hosts without babeltrace2 skip the pass rather than fail.  It
deliberately uses
`rt-budgets-check.py --schema-only` for freshly generated trace artifacts:
`budget-ns` remains in the artifact for analysis, while the known open
over-budget net tail stays tracked by the latency tasks instead of breaking the
coverage gate.  The IRQ CSV must still be generated with the expected header,
but QEMU `lkl-netd` no longer requires a non-empty IRQ row because the hostnet
backend is in-process and intentionally avoids a VirtIO/MMIO interrupt path.
Hardware IRQ rows belong to the separate FU740 validation track.
The scheduler CSV also includes `measure_irq` and `measure_irq_summary`
sections: when an IRQ claim and matching IST dispatch both fall inside a raw
measured LKL window, they report the interrupt-to-IST latency by mode, sample,
IRQ, and target pid.  That keeps net `state_intr` samples separable from pure
scheduler/IPC spans in the same artifact.
The same scheduler CSV now includes `measure_critical_state_summary` and
`measure_critical_transition_summary` sections, which aggregate each sample's
top state and top transition by mode so recurring candidates stand out without
manual grouping.
The CTF exporter uses the same compact stream layout as before, but the event
metadata now gives the §11 correlation payloads semantic field names instead of
only raw `d1`/`d2` columns: IPC events expose `srcvid`/`peer_pid`, scheduler
state exposes `pid`/`tid`, LKL host events expose `op`/`value`, measured windows
expose `mode`/`sample`, IRQ events expose `irq`/`target_pid`, and PI boosts
expose packed `pid_tid`/`old_new_priority`.  That makes the Trace
Compass/Babeltrace view line up with the `.sched.csv` critical-path summaries
without changing the binary trace format.
Node1 artifact-flow check (CPUS=8, `eee831c1` clean archive with
the LKL rv64 external copied in): both `tracelogger-lkl-netd` and
`tracelogger-lkl-fsd` passed, wrote `.sched.csv`, `.lkl-host.csv`, and `.ctf/`
artifacts, and `babeltrace2` parsed both CTF directories.  The kept net trace
reported `net max=14944020 ns` and `net-rt max=13092540 ns`; its worst
`measure_critical` rows were `state_intr=12610860 ns` with
`state_running->comm_smsg=3033180 ns`, and `state_receive=13092540 ns` with
`state_running->comm_smsg=1187100 ns`.  LKL host-op waits stayed below the
request target (`sem_down max=1307790 ns`, `mutex_lock max=1484670 ns`).  The
kept fs trace reported `fs max=2660070 ns` and `fs-rt max=13748730 ns`; its
worst rt row was `state_receive=4735200 ns` with
`state_running->comm_smsg=3185250 ns`, while host-op waits stayed below target
(`mutex_lock max=341340 ns`, `timer_set_oneshot max=442080 ns`).  This
strengthens, but does not close, the current conclusion: the open LKL latency
miss is visible in scheduler/IPC critical spans while measured LKL host waits
remain sub-budget.
For `tracelogger-lkl-netd`, net windows show large receive/running/condvar state
totals (`state_receive max=22227990 ns`, `state_running max=18387180 ns`,
`state_condvar max=17057880 ns`) and net-rt similarly shows
`state_running max=24276390 ns`, while the captured host-op waits remain below
the 2 ms request target.  The same windows include balanced IPC pairs and host-op
events (`net comm_smsg=11/comm_reply=11, lkl_host_enter=38/lkl_host_exit=38`;
`net-rt comm_smsg=13/comm_reply=12, lkl_host_enter=24/lkl_host_exit=24`), plus
IRQ/IST events on the net path.  The largest recurring net transitions are IPC
edges rather than host waits (`net state_running->comm_reply max=6091230 ns`,
`net state_running->comm_smsg max=3141660 ns`; `net-rt state_receive->comm_reply
max=2550570 ns`, `net-rt state_running->comm_smsg max=2140920 ns`).  For
`tracelogger-lkl-fsd`, normal fs windows are much smaller
(`state_running max=2795250 ns`, `state_reply max=1754220 ns`), while fs-rt
still carries larger clipped running/reply/receive spans
(`state_running max=22389090 ns`, `state_receive max=14725080 ns`) with IPC and
host-op events present (`fs-rt comm_smsg=20/comm_reply=20,
lkl_host_enter=25/lkl_host_exit=25`).  The largest fs-rt transitions include
`lkl_host_exit->comm_reply max=2160120 ns` and `state_running->comm_smsg
max=2049720 ns`, again pointing at the boundary between LKL completion,
scheduler state, and IPC reply/send rather than a standalone host-op wait.  This
is not a new budget row; it is stronger localization that the remaining misses
are visible in scheduler/IPC state spans rather than the currently measured LKL
host-op waits.

Current-HEAD reference-host artifact check (CPUS=8, `2d1919ce` clean
archive with the LKL rv64 external copied in): both traced LKL modes passed
headlessly and generated `.sched.csv`, `.lkl-host.csv`, and `.ctf/` artifacts;
`babeltrace2` parsed the net and fs CTF directories (360 and 274 events).  Net
still misses the request target (`net max=15771360 ns`) and under-load wake
target (`net-rt max=14401800 ns`).  Its top critical states are
`state_intr max=13149870 ns` for normal net and `state_condvar max=14401800 ns`
for net-rt; largest top-transition summaries stay at IPC/scheduler edges
(`state_running->comm_smsg max=3062580 ns`,
`lkl_host_exit->comm_reply max=2193090 ns`).  Fs normal remains close but above
target in this traced sample (`fs max=2763720 ns`), while fs-rt still misses
(`fs-rt max=13603230 ns`); fs-rt top states are `state_receive max=4279500 ns`
and `state_running max=3480810 ns`, with
`state_running->comm_smsg max=2606670 ns`.  LKL host waits are mostly below the
2 ms request target (`net sem_down max=904740 ns`, `fs mutex_lock max=378060
ns`, `fs timer_set_oneshot max=271230 ns`), with one net `mutex_lock` summary at
`2013930 ns`.  The conclusion remains unchanged: the current miss needs
scheduler/IPC/TCG localization, not host-lock tuning or a zero-copy data path.

IRQ/IST tracepoint sanity check (reference-host, CPUS=8, `32ab4be1`): a
clean-archive `scripts/qemu-regress.sh --mode tracelogger-lkl-netd --timeout 240
--keep-logs` run passed, and the retained scheduler summary reported
`irq_claim,4` and `ist_dispatch,4`.  Exporting the same log through
`scripts/rt-trace-ctf.py` and reading it with `babeltrace2` showed named
`irq_claim` and `ist_dispatch` events in the CTF stream.  This proves the LKL
net IST path carries both correlation endpoints through the host tools; it does
not replace the missing measured interrupt-to-IST latency budget row.
Kept tracelogger runs now also emit `.irq.csv`: `scripts/rt-trace-irq.py` pairs
`irq_claim` records with the next `ist_dispatch` for the same target pid and
reports min/p50/p99/max by IRQ and pid, giving the future IRQ budget row a
reproducible host-side extractor.
Current-HEAD reference-host artifact check (CPUS=8, `a41767cd` clean archive
with the LKL rv64 external copied in): `make check-lkl-trace` passed headlessly
and generated `.sched.csv`, `.rt-budget.md`, `.irq.csv`, `.lkl-host.csv`, and
`.ctf/` artifacts for both traced LKL modes.  The generated budget blocks carry
`kernel-git-sha: a41767cd`, and `babeltrace2` parsed the fs and net CTF
directories (252 and 372 events).  The scheduler CSV now carries the measuring
process pid on each `measure` row and repeats it as `sample_pid` on each
`measure_critical` row, separately from the top in-window scheduler pid/tid; in
this run the measured client pids were fs `12297`, fs-rt `16393`, net `24585`,
and net-rt `28681`.  The run still misses the LKL targets:
`fs max=2882850 ns`, `fs-rt max=14401740 ns`, `net max=17923980 ns`, and
`net-rt max=14958450 ns`.  Top critical states still point at scheduler-visible
spans (`fs-rt state_receive max=5122380 ns`,
`net state_intr max=15204030 ns`, `net-rt state_receive max=14958450 ns`), with
recurring IPC/scheduler transitions such as
`fs-rt state_running->comm_smsg max=3871650 ns` and
`net state_running->comm_smsg max=3519480 ns`.  The fs host waits stayed below
the request target (`mutex_lock max=1055820 ns`,
`timer_set_oneshot max=84270 ns`), and net IRQ 40 paired to pid 7 five times
(`max=2819700 ns`).  The net host-op summary also reported
`mutex_lock max=4294216696 ns` with an unmatched-enter warning, so this sample is
not clean evidence against host-lock waits; it is still localization evidence,
not closure of the open LKL latency miss or justification for a zero-copy data
path.

Current-HEAD reference-host artifact check (CPUS=8, `8097782d` clean archive
with the LKL rv64 external copied in): `make check-lkl-trace` passed headlessly
and generated `.sched.csv`, `.rt-budget.md`, `.irq.csv`, `.lkl-host.csv`, and
`.ctf/` artifacts for both traced LKL modes.  `babeltrace2` parsed the fs and
net CTF directories (185 and 419 events).  The run still misses the traced LKL
targets: `fs max=3045420 ns`, `fs-rt max=8848320 ns`,
`net max=20572740 ns`, and `net-rt max=13020390 ns`.  The new in-window IRQ
rows show net IRQ 40 to pid 7 is not the dominant tail in this sample:
`measure_irq_summary` reports normal-net `max=955680 ns` and net-rt
`max=533370 ns`, while the standalone `.irq.csv` reports `max=960840 ns`.
Host waits also stayed below the 2 ms request target (`net sem_down max=1239060
ns`, `net mutex_lock max=350160 ns`, `fs mutex_lock max=493740 ns`).  The
remaining large critical spans are scheduler-visible states and IPC edges:
normal net has `state_intr max=16280970 ns` and
`state_receive->comm_smsg max=4393920 ns`, net-rt has
`state_condvar max=13020390 ns` and `lkl_host_exit->lkl_host_enter max=1791300
ns`, while fs-rt has `state_receive max=4799940 ns` and
`state_running->comm_reply max=1341210 ns`.  This narrows the current diagnosis:
the net interrupt endpoint is visible and sub-budget in-window, so the open
latency miss remains in scheduler/IPC/TCG behavior around the LKL domain rather
than IRQ delivery or measured LKL host-op waits.

Current-HEAD reference-host artifact check after delegated virtio-MMIO admission
(CPUS=8, `f26e62e6` clean archive with the LKL rv64 external copied
in): `make check-lkl-trace` passed headlessly and generated `.sched.csv`,
`.rt-budget.md`, `.irq.csv`, `.lkl-host.csv`, and `.ctf/` artifacts for both
traced LKL modes.  `babeltrace2` parsed the fs and net CTF directories (239 and
405 events).  The run still misses the traced LKL targets:
`fs max=2621130 ns`, `fs-rt max=11055180 ns`, `net max=15912450 ns`, and
`net-rt max=15083820 ns`.  Net IRQ 40 is visible but not consistently
sub-budget in this sample: in-window IRQ rows report normal-net
`max=991140 ns` and net-rt `max=2013720 ns`, with the standalone `.irq.csv`
matching the 2.013 ms maximum.  Host waits remain mostly below the 2 ms request
target (`net sem_down max=693750 ns`, `net mutex_lock max=944430 ns`), while fs
reports one `mutex_lock max=2424000 ns`.  The largest critical spans are still
scheduler-visible states and IPC edges rather than a sealed virtio mapping path:
normal net has `state_intr max=13634460 ns`, net-rt has
`state_condvar max=15083820 ns`, fs-rt has `state_receive max=4300380 ns`, and
the largest repeated transition in the sample is
`state_running->comm_smsg max=3092100 ns`.  Delegated MMIO therefore closes the
direct self-claim containment gap, but it does not close the open latency item;
the remaining evidence still points at scheduler/IPC/TCG behavior around LKL
completion and native wake interference.

Current-HEAD reference-host artifact check after moving virtio-MMIO delegation behind
`/dev/virtio-mmio` (CPUS=8, `59b97fe1` clean archive with the LKL
rv64 external copied in): `make check-lkl-trace` passed headlessly and generated
`.sched.csv`, `.rt-budget.md`, `.irq.csv`, `.lkl-host.csv`, and `.ctf/`
artifacts for both traced LKL modes.  `babeltrace2` parsed the fs and net CTF
directories (267 and 397 events).  The traced LKL targets still miss:
`fs max=2971320 ns`, `fs-rt max=14552550 ns`, `net max=15447450 ns`, and
`net-rt max=14148750 ns`.  Net IRQ 40 is visible and close to the 1 ms level in
this sample: in-window IRQ rows report normal-net `max=879510 ns` and net-rt
`max=1083210 ns`, while the standalone `.irq.csv` reports `max=1085550 ns`.
Host waits stay below the 2 ms request target (`net sem_down max=727740 ns`,
`net mutex_lock max=1110660 ns`, `fs mutex_lock max=274080 ns`).  The largest
critical spans remain scheduler-visible states and IPC/LKL-boundary edges:
normal net has `state_intr max=13385580 ns`, net-rt has
`state_condvar max=13949940 ns`, fs-rt has `state_receive max=4703670 ns`, and
the largest transition in the sample is `state_running->comm_smsg max=3972060
ns`.  Re-reading the same logs with CPU attribution in `rt-trace-sched.py`
shows the largest critical scheduler states spread across CPUs rather than a
single saturated hart: normal net `state_intr` on CPU 4, net-rt `state_condvar`
on CPU 6, fs-rt `state_receive` on CPU 1, and normal fs `state_running` on CPU
0.  A pid-only client filter on these logs still mixes the `*-rt` measuring
thread with its detached load thread, so newer `lkl-trace:` lines now include
`tid=` and `rt-trace-sched.py` filters client-state rows by pid+tid when that
field is present.  Moving the parent-side MMIO grant into a dedicated service
improves the authority boundary, but does not close the open latency item; the
next latency work still needs tid-aware scheduler/IPC/TCG localization rather
than host-lock tuning or zero-copy.

Tid-aware trace refresh (reference-host, CPUS=8, `60696fc0` clean archive
with the LKL rv64 external copied in): `make check-lkl-trace` passed
headlessly.  `lkl-trace:` lines now carry `pid=` and `tid=` (`tid=1` for all
measured samples in this run), and `babeltrace2` parsed the fs and net CTF
directories (317 and 428 events).  The traced LKL targets still miss:
`fs max=2759190 ns`, `fs-rt max=13711710 ns`, `net max=16259310 ns`, and
`net-rt max=16067940 ns`.  Tid-filtered client-state summaries show normal
fs/net clients mostly waiting in `STATE_REPLY` (`fs max=1308990 ns`, `net
max=6634380 ns`), while the under-load native probes still have long measuring
thread spans (`fs-rt STATE_RUNNING max=6226620 ns`, `net-rt STATE_RUNNING
max=6959190 ns`, plus reply waits up to `fs-rt max=4206120 ns` and `net-rt
max=5300310 ns`).  All-thread critical rows still expose background LKL helper
waits (`fs-rt state_condvar max=11222730 ns`, `net state_condvar max=16065300
ns`, `net-rt state_condvar max=14575050 ns`).  Host waits remain below the
request target (`fs mutex_lock max=1196220 ns`, `net sem_down max=1002630 ns`,
`net mutex_lock max=1880610 ns`), but net IRQ 40 now has a standalone and
in-window `max=2370960 ns`.  This keeps the latency item open and shifts the
next diagnostic to tid-aware RT probe scheduling, IPC reply timing, and net IRQ
tail correlation.

Critical-row client attribution refresh (reference-host replay, CPUS=8):
`rt-trace-sched.py` now adds `client_top_state`, `client_state_ns`,
`client_tid`, and `client_cpu` to each `measure_critical` row.  Replaying the
kept `tracelogger-lkl-fsd` log from the clean archive shows the `fs-rt` miss
directly in the measured client: every `fs-rt` sample's client top state is
`state_reply`, with `client_state_ns` reaching `5006400`, while the global top
state alternates between scheduler-visible `state_running` and `state_receive`.
That narrows the next §11 probe to reply-path timing and the peer that holds the
client in reply, rather than another host-lock or whole-log gap pass.
The same replay now emits `measure_ipc*` rows keyed by COMM event, srcvid, and
peer pid.  For the `fs-rt` windows, replies to the measured client pid `16394`
arrive through srcvids `1` and `3` (`7` and `13` events respectively), while
sends inside the same windows target pid `1` and LKL/fs pid `9`; that gives the
next trace pass concrete peers to label instead of treating all reply time as
anonymous scheduler delay.
The IPC rows also decode the existing COMM payloads: `comm_smsg` splits srcvid
into `src_tid` and server `src_scoid`, while `comm_reply` decodes `src_tid` from
the reply token.  On the same fs replay, traffic to LKL/fs pid `9` is
`src_tid=2, src_scoid=11`, and replies through srcvid `3` decode to
`src_tid=2`; the remaining srcvid `1` replies decode to tid `0`, which keeps the
next probe honest about the still-opaque reply source instead of guessing.
The `measure_gap` rows now carry the same raw and decoded payloads for the
largest in-window adjacent transition.  In the fs replay, samples 1 and 4 have
their largest gap ending at `comm_reply` with payload `srcvid=1, peer_pid=16394`
(2.73768 ms and 1.08753 ms), proving those particular gaps end at a reply to
the measured client rather than merely near a reply-class event.

Native-wake split marker / trace-clock refresh (reference-host replay, CPUS=8): the `lkl-measure` under-load path now emits a raw
`lkl_measure_wake` trace event immediately after `nanosleep()` returns, then
closes the raw measured window before printing the `lkl-trace:` diagnostic
line.  The host scheduler and CTF exporters scale raw `clock_cycles()` offsets
with the boot `cycles_per_sec` value instead of treating raw low-32-bit trace
ticks as nanoseconds.  A fresh `tracelogger-lkl-fsd` run passed headlessly and
kept `.sched.csv`, `.rt-budget.md`, `.irq.csv`, `.lkl-host.csv`, and `.ctf/`
artifacts.  Replaying that log with cycle scaling reports
`measure_wake_summary,fs-rt,5,20226000,30657000,30657000` and raw-window
`fs-rt max=50883000 ns`, while the guest-visible `CLOCK_MONOTONIC` row still
reports `fs-rt max=6099300 ns`.  The scheduler CSV now emits a `measure_clock`
row when a raw marker pair and `lkl-trace:` serial row describe the same sample;
on this replay the fs-rt trace-vs-serial deltas range from `-873300 ns` to
`50663900 ns`.  That keeps the §11 latency item open and narrows the next probe
to correlating trace `clock_cycles()` with guest monotonic time and the decoded
reply path, not to another serial-output or host-lock cleanup.

Superseded pending re-measurement: the two paragraphs below, and
the trace-clock figures in the paragraph above them, were produced before the
counter correction. `clock_cycles()` reads the CYCLE counter while the consumer
scaled by `cycles_per_sec`, which describes the TIME counter, so every
trace-clock span here is inflated by the ratio between them (about 300 on the reference host).
The trace-versus-monotonic divergence these numbers document is therefore not
evidence of a guest-monotonic stall; it is the shape that bug produces. The ring
now stamps with `cpu_clock_ticks()`. Re-run the probe before drawing any
conclusion from these rows, and do not cite them as an open §11 finding until
that happens. The pi-boost and hard-IRQ sections above show what re-measurement
did to comparable numbers.

Trace/monotonic sync probe (reference-host, CPUS=8): `lkl-measure` now emits
paired `lkl_measure_mono_low/high` events around each native-wake begin/wake/end
marker.  The host scheduler CSV emits `measure_mono` rows with the raw trace
timestamp, monotonic timestamp, and offset, plus `measure_mono_span` rows that
compare trace-clock and monotonic deltas for the same user interval.  A fresh
`tracelogger-lkl-fsd` run passed headlessly.  Its fs-rt `measure_mono_span`
rows show trace-clock begin-to-end spans of 58.044 / 8.292 / 16.128 / 7.860 /
7.398 ms, while the matching monotonic spans are 1.1927 / 1.0345 / 0 / 0 / 0
ms.  The remaining miss is therefore not just an anonymous reply attribution
problem: under this traced load, `clock_cycles()` continues advancing while the
guest monotonic value observed by the measuring thread can stall or lag.  The
next optimization/diagnostic must inspect qtime/timer update behavior in the
native wake path before using raw trace spans as scheduler-delay proof.
The scheduler CSV also emits `measure_deadline` rows comparing the monotonic
sync points to the `lkl-trace:` deadline/after fields.  Replaying the same
reference-host fs trace shows every fs-rt sample was already late at the begin marker
(`begin_late_ns` 1.3357 / 5.2870 / 5.8009 / 7.0876 / 7.5072 ms), and
`end_vs_serial_after_ns` is zero.  That rules out `nanosleep()` itself as the
delay source for those samples; the next probe is the scheduling gap before the
measuring thread re-enters the loop for the next deadline.
Windowed pre-context refresh (reference-host, CPUS=8): tracelogger now keeps
32 raw records of pre-window context and emits them when an LKL measured window
starts, so the analyzer can see the measured thread's preceding state changes.
A fresh `tracelogger-lkl-fsd` run passed headlessly.  The fs-rt
`measure_entry` rows show last pre-begin ready spans of 22.149 / 6.549 / 6.324 /
6.006 / 6.123 ms; the same run still misses under-load native wake
(`max-ns: 5793400`) while normal fs request stays below budget (`max-ns:
1126200`).  This points at the measured RT thread spending milliseconds ready
or otherwise not re-entering the loop before the next deadline, rather than a
late `nanosleep()` return inside the measured window.
The same analyzer now reports the largest same-CPU state span from another
thread during each pre-begin ready span.  Replaying the kept fs trace shows CPU0
is dominated by pid 1/tid 4 during those spans (`state_receive` for 22.149 ms in
sample 0, then `state_running` for 4.968 / 4.626 / 4.404 / 4.563 ms).  The next
probe is therefore to identify pid 1/tid 4 and why it can occupy the RT probe's
pinned CPU while the probe is ready.
Serial-output deperturbation (reference-host, CPUS=8): traced
`lkl-measure` no longer prints each `lkl-trace:` row from inside the timed
sampling loop.  It records the per-sample timestamps in memory and emits the
serial diagnostics after the normal request loop or after the RT interference
load thread stops.  Fresh headless traced runs still pass and still miss the
2 ms target, but the native-wake rows are no longer dominated by self-inflicted
serial I/O: `tracelogger-lkl-fsd` reports fs `max-ns: 1078500` and fs-rt
`max-ns: 1240300`; `tracelogger-lkl-netd` reports net `max-ns: 2334500` and
net-rt `max-ns: 1552600`.  The remaining traced net request miss is now small
enough to continue scheduler/IPC attribution without treating per-sample serial
printing as part of the measured path.
UDP echo benchmark cleanup (reference-host, CPUS=8): `udp_echo_fd()` now
sends one datagram per measured sample and retries reads after `EAGAIN` instead
of re-sending a duplicate packet on every retry.  This removes stale-reply
undercounts from the net benchmark.  `lkl-netd-http-split` now passes with
per-sample net outliers at samples 5 and 9 (`3698900` / `3476700` ns), proving
the tail is recurring and not just first-sample warmup.  A normal
`lkl-netd-http` acceptance run still passes functionally but misses the 2 ms
latency gate: net `max_ns=4298700`, net-rt `max_ns=3783900`, net-rt-step
`max_ns=3783900`.  The next fix must target the net request/host path itself.

PI tracepoint sanity check (local): the kernel PI turnstile paths
now emit a SYSTEM-class `pi_boost` event whenever they change an owner's
inherited effective priority.  The CTF exporter and scheduler summary name that
event, and the synthetic exporter smoke tests include it.  This adds PI
visibility to the same trace timeline as IRQ, IPC, scheduler, and LKL host-op
records; it is not a new latency budget row.

Instrumentation overhead gate (reference-host, CPUS=8, `c5ae8d91`): the
`rt-check` and `rt-check-instr` clean-tree runs each passed 3/3 boots.  The
comparison script now has optional threshold enforcement; with a deliberately
loose 2x ceiling it fails the current retained logs, so the exporter overhead
item remains open.  `rt-latency` max stays below 2x (`1.820`) but p99 reaches
`4.116`; the 500 us `timer-jitter` interval is also noisy (`max_ratio=13.983`,
`p99_ratio=9.866`).  Other timer intervals are below 2x, and the 100 us interval
is actually lower under instrumentation in this sample.  This proves the
overhead gate can fail closed on the reference host, but it does not justify a bounded
overhead claim yet; the next step is to separate real trace cost from short
interval timer-jitter noise before choosing an acceptance ceiling.

Repeated overhead sample (reference-host, CPUS=8, `d960ff3c` plus the
delta-capable comparator follow-up): a clean archive at
`/tmp/rtmux-ref-overhead-d960ff3c` passed five `rt-check` boots and five
`rt-check-instr` boots.  The worst-run ratio view no longer shows the earlier
large 500 us jitter regression, but a 10 ms timer p99 ratio still spikes
(`13.245`) because the baseline p99 is only 84.4 us.  Absolute deltas tell the
usable story for this run: worst-run p99 delta tops out at 1.0335 ms, worst-run
max delta at 268.5 us, median max delta at 1.0119 ms, and median p99 delta at
48.8 us.  `rt-check-compare.py --max-max-delta-ns 2000000
--max-p99-delta-ns 2000000` passes for both worst-run and median aggregation on
the retained logs.  This gate is now reproducible as `make check-trace-overhead`
(`TRACE_OVERHEAD_REPEAT`, `TRACE_OVERHEAD_TIMEOUT`, and
`TRACE_OVERHEAD_DELTA_NS` are overridable; reference-host uses `CPUS=8`).  This is still
evidence for the overhead gate, not closure of the CTF exporter item.  The
machine-checkable half of the Trace Compass criterion is now closed on any host
with babeltrace2 (reference-host among them): the trace postprocess parses each real
captured CTF with babeltrace2, the reader Trace Compass is built on, so a
real-data-only malformation fails the run rather than waiting on a manual open.  What remains is the visual critical-path confirmation
in the Trace Compass GUI and the real LKL latency root cause, neither of which is
machine-automatable here.

```perf-evidence
claim: trace instrumentation overhead stays inside the retained absolute delta gate
metric: max and p99 latency delta ns
command: make check-trace-overhead
config: reference-host CPUS=8, five clean rt-check boots and five rt-check-instr boots, commit d960ff3c plus comparator follow-up
baseline: 5 rt-check logs in /tmp/rtmux-ref-overhead-d960ff3c, worst-run baseline rows retained
result: 5 rt-check-instr logs in /tmp/rtmux-ref-overhead-d960ff3c, worst-run p99 delta 1033500 ns and max delta 268500 ns
rollback-threshold: max and p99 deltas must stay <= 2000000 ns or the instrumentation overhead claim is withdrawn
```

Supervised-restart recovery: when an LKL domain crashes,
`lkl-supervisor` restarts a fresh generation and reports the client-visible
outage — from the dead domain's namespace path vanishing to the new generation
republishing it.  Measured `restart_ms=1786` for `lkl-netd` via
`scripts/qemu-regress.sh --mode lkl-netd-restart` on the reference host (CPUS=8; ~1286 on
local single-vCPU).  The `lkl-fsd-restart` block-copy crash gate
reported `restart_ms=1874` on the reference host.  This is a
coarse recovery bound dominated by the fresh LKL boot, not a realtime metric or
an RT budget; it is recorded so the restart cost is a measured number rather than
a promise (see the §11.2 supervised-restart item).

```rt-budget
class: LKL absent-domain request round trip
command: make check-rt (guest: lkl-gate)
config-hash: unknown
target: qemu-system-riscv64 virt
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT
opensbi: unknown
kernel-git-sha: unknown
samples: 0
max-ns: 0
p99-ns: 0
histogram-artifact: artifacts/rt/lkl-gate.txt
```

```rt-budget
class: LKL ext4 request round trip
command: scripts/qemu-regress.sh --mode lkl-fsd-tree --timeout 360 --keep-logs (guest: lkl-measure fs 25)
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: f800ee1a+steady-load-probe
samples: 25
max-ns: 1300200
p99-ns: 1300200
histogram-artifact: /tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/lkl-fsd-tree-1.log
```

```rt-budget
class: LKL ext4 under-load native wake
command: scripts/qemu-regress.sh --mode lkl-fsd-tree --timeout 360 --keep-logs (guest: lkl-measure fs-rt 100)
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: f800ee1a+steady-load-probe
samples: 100
max-ns: 1624900
p99-ns: 1413500
histogram-artifact: /tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/lkl-fsd-tree-1.log
```

```rt-budget
class: LKL ext4 under-load native wake step diagnostic
command: scripts/qemu-regress.sh --mode lkl-fsd-tree --timeout 360 --keep-logs (guest: lkl-measure fs-rt 100)
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: f800ee1a+steady-load-probe
samples: 100
max-ns: 1392600
p99-ns: 1002000
histogram-artifact: /tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/lkl-fsd-tree-1.log
```

```rt-budget
class: LKL ext4 under-load native wake, split CPUs diagnostic
command: scripts/qemu-regress.sh --mode lkl-fsd-tree-split --timeout 360 --keep-logs (guest: lkl-measure fs-rt 100 trace split)
config-hash: sha256:542de6d4049859dc1000b6832eaedfeaef469e00d552e3d26a3de62d354cdb66
target: qemu-system-riscv64 11.0.1 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: copied-tree
samples: 100
max-ns: 10918500
p99-ns: 10780000
histogram-artifact: build/lkl-logs/lkl-fsd-tree-split-1.log
```

```rt-budget
class: LKL ext4 under-load native wake, isolated server diagnostic
command: scripts/qemu-regress.sh --mode lkl-fsd-tree-isolated --timeout 360 --keep-logs (guest: lkl-runmask 0x2 lkl-fsd, lkl-measure fs-rt 100 trace split)
config-hash: sha256:542de6d4049859dc1000b6832eaedfeaef469e00d552e3d26a3de62d354cdb66
target: qemu-system-riscv64 11.0.1 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: copied-tree
samples: 100
max-ns: 8315300
p99-ns: 8031300
histogram-artifact: build/lkl-logs/lkl-fsd-tree-isolated-1.log
```

The network blocks below were reclassified from `PB-IOMMU-ABSENT` after review.
The undescribed-stream condition is inferred from the recorded QEMU mode and
platform setup; the retained measurements did not log the stream metadata.

```rt-budget
class: LKL network request round trip
command: scripts/qemu-regress.sh --mode lkl-netd-http --timeout 360 --keep-logs (guest: lkl-measure net 10)
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT, PB-IOMMU-UNDESCRIBED
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: f800ee1a+steady-load-probe
samples: 10
max-ns: 1732200
p99-ns: 1732200
histogram-artifact: /tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/lkl-netd-http-1.log
```

```rt-budget
class: LKL network request round trip, split CPUs diagnostic
command: scripts/qemu-regress.sh --mode lkl-netd-http-split --timeout 300 --keep-logs (guest: lkl-measure net 10 trace, lkl-measure net-rt 100 trace split)
config-hash: sha256:9052eea6e36ac43d7b053f59b2a6cc9775e933f1b77f7942cca1cf3eeaa12a3b
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT, PB-IOMMU-UNDESCRIBED
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 71ca0956+hostnet7
samples: 10
max-ns: 1806000
p99-ns: 1806000
histogram-artifact: /tmp/rtmux-goal-current/build/lkl-logs/lkl-netd-http-split-1.log
```

```rt-budget
class: LKL network request round trip, isolated server diagnostic
command: scripts/qemu-regress.sh --mode lkl-netd-http-isolated --timeout 360 --keep-logs (guest: lkl-runmask 0x2 lkl-netd, lkl-measure net 10 trace)
config-hash: sha256:542de6d4049859dc1000b6832eaedfeaef469e00d552e3d26a3de62d354cdb66
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT, PB-IOMMU-UNDESCRIBED
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 79e46994
samples: 10
max-ns: 1836500
p99-ns: 1836500
histogram-artifact: /tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/lkl-netd-http-isolated-1.log
```

```rt-budget
class: LKL network under-load native wake
command: scripts/qemu-regress.sh --mode lkl-netd-http --timeout 360 --keep-logs (guest: lkl-measure net-rt 100)
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT, PB-IOMMU-UNDESCRIBED
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: f800ee1a+steady-load-probe
samples: 100
max-ns: 2158400
p99-ns: 2089700
histogram-artifact: /tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/lkl-netd-http-1.log
```

```rt-budget
class: LKL network under-load native wake step diagnostic
command: scripts/qemu-regress.sh --mode lkl-netd-http --timeout 360 --keep-logs (guest: lkl-measure net-rt 100)
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT, PB-IOMMU-UNDESCRIBED
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: f800ee1a+steady-load-probe
samples: 100
max-ns: 2178600
p99-ns: 1631800
histogram-artifact: /tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/lkl-netd-http-1.log
```

```rt-budget
class: LKL network under-load native wake, split CPUs diagnostic
command: scripts/qemu-regress.sh --mode lkl-netd-http-split --timeout 300 --keep-logs (guest: lkl-measure net-rt 100 trace split)
config-hash: sha256:9052eea6e36ac43d7b053f59b2a6cc9775e933f1b77f7942cca1cf3eeaa12a3b
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT, PB-IOMMU-UNDESCRIBED
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 71ca0956+hostnet7
samples: 100
max-ns: 1072700
p99-ns: 642700
histogram-artifact: /tmp/rtmux-goal-current/build/lkl-logs/lkl-netd-http-split-1.log
```

```rt-budget
class: LKL network under-load native wake, isolated server diagnostic
command: scripts/qemu-regress.sh --mode lkl-netd-http-isolated --timeout 360 --keep-logs (guest: lkl-runmask 0x2 lkl-netd, lkl-measure net-rt 100 trace split)
config-hash: sha256:542de6d4049859dc1000b6832eaedfeaef469e00d552e3d26a3de62d354cdb66
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT, PB-IOMMU-UNDESCRIBED
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 79e46994
samples: 100
max-ns: 2230600
p99-ns: 1684500
histogram-artifact: /tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/lkl-netd-http-isolated-1.log
```

```rt-budget
class: LKL network blocked-poll timeout
command: scripts/qemu-regress.sh --mode lkl-netd-http --timeout 360 --keep-logs (guest: lkl-measure net-blocked 3)
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT, PB-IOMMU-UNDESCRIBED
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 41c23e48
samples: 3
max-ns: 1006836900
p99-ns: 1006836900
histogram-artifact: /tmp/rtmux-ref-lkl-budget-41c23e48/build/lkl-logs/lkl-netd-http-1.log
```

```rt-budget
class: LKL network client-handle revoke
command: scripts/qemu-regress.sh --mode lkl-netd-revoke --timeout 180 --keep-logs (guest: lkl-measure net-revoke 1)
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT, PB-IOMMU-UNDESCRIBED
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: fba8753a+net-tx-revoke
samples: 1
max-ns: 26838400
p99-ns: 26838400
histogram-artifact: /tmp/rtmux-ref-49156dc3-1783449438/build/lkl-logs/lkl-netd-revoke-1.log
```

### Capability revocation latency

Revocation has two cost centers with different bounds.

The per-process cap-group scan (cap_group_retire in kernel/cap/table.c) loops over
one process endpoint-cap table of fixed size RTMUX_PROCESS_ENDPOINT_CAP_SLOTS
(128, in objects.h), so it is a fixed 128-slot scan; it decides pinned vs unpinned
per slot in that single pass. When such a scan runs standalone, under only the cap
table lock (a plain atomic spinlock, not an interrupt-disabling kspinlock), it
keeps interrupts enabled and does not add to the non-preemptible interrupt-off
budget.

Connection teardown revokes the endpoint caps that reference the dying connection
across every process: endpoint_cap_revoke_if_present in kernel/ipc/connect.c walks
process_vector and revokes the connection object from each process table via
rtmux_cap_revoke_object_context (table.c). That scan costs 128 slots once, plus, for
every slot naming the dying object, one cap_group_retire pass, itself a 128-slot
scan. So the per-table work is O(S) in the common case of one cap per object and
O(S squared) worst case (S = 128) when a process holds many caps over one object
in distinct revocation groups. Distinct groups over
one object come from repeated independent rtmux_cap_alloc or cross-table
rtmux_cap_transfer_to, which mints a fresh destination group; delegation does not,
because a delegated cap shares its parent group, and rtmux_cap_revoke_object_context
kills a whole group on its first matching slot, so same-group caps collapse to one
unit of work. Total scan work is thus O(num_processes times S) common and
O(num_processes times S squared) worst case, adversarially reachable (one process
transferring or allocating up to 128 caps over one object in distinct groups).

That scan does not run in the interrupt-off budget. endpoint_cap_revoke_if_present
pins one process at a time under process_vector_slock (a kspinlock), drops the lock,
then runs the cap-table scan with interrupts enabled, then unpins. The pin blocks the
process soul-free (kext_process_destroy does vector_rem then process_wait_unpinned
before object_free), so prp->endpoint_caps stays valid across the unlocked scan, and
process_vector indices are stable across the drop so the walked set is unchanged. The
interrupt-off window is therefore only the O(1) pin per process, num_processes small
disjoint windows rather than one O(num_processes times S squared) window. The
adversarial S squared work still exists as total CPU cost but is preemptible and off
the non-preemptible budget. This closed the endpoint-revoke hardening item that
docs/typed-object-caps-prereqs.md section C described.

The endpoint-revoke-under-churn row below measures the full endpoint detach on
reference-host CPUS=8 under multi-thread TCG (max about 12.7 ms, p99 about 10.5 ms). That
time is not the cap-table scans: it is attributed to the cross-hart RCU-sched
quiescence drain that connection and channel teardown wait on (an
rcu_sched_synchronize) before freeing the connect_t, which is bounded by peer
kernel-call quiescence rather than a compile-time constant, and is TCG-inflated at
this scale. The measured detach exercises the common one-cap-per-object shape, so
it does not surface the adversarial S squared window; that window is bounded by
analysis above, not by this sample. So capability revocation is bounded by
fixed-size cap-table scans (per-process constant in the common case, quadratic in
the per-object cap count only under the adversarial pattern, cross-process linear
in the process count) plus a quiescence-bounded RCU drain, and the measured detach
latency is the drain. This is the revoke and revoke-latency artifact the
capability-security evidence row requires for the common one-cap-per-object shape.
The typed process/thread cap direction (see docs/typed-object-caps-prereqs.md)
reuses this exact fan-out, so its per-operation revoke latency is the same and is
already characterized here for that common shape; teardown frequency changes
aggregate throughput, not the per-operation interrupt-off window that the realtime
budget bounds. The adversarial O(S squared) cost is now off the interrupt-off budget
entirely (the scan runs interrupts-enabled after the per-process pin), so it is
preemptible CPU work, not a non-preemptible-window concern.

```rt-budget
class: Endpoint revoke under sender churn
command: CPUS=8 scripts/qemu-regress.sh --mode revoke-stress --timeout 120 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-TLB-SFENCE
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
samples: 5
max-ns: 12655200
p99-ns: 10453500
histogram-artifact: /tmp/rtmux-rcu-cpus8/build/lkl-logs/revoke-stress-1.log
```

```rt-budget
class: Unrelated high-priority IPC during endpoint revoke
command: CPUS=8 scripts/qemu-regress.sh --mode revoke-stress --timeout 120 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME, PB-TLB-SFENCE
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
samples: 5
max-ns: 2331500
p99-ns: 2242100
histogram-artifact: /tmp/rtmux-rcu-cpus8/build/lkl-logs/revoke-stress-1.log
```

```rt-budget
class: namespace round-trip chain throughput
command: make check-rt (guest: namespace-roundtrip 25)
config-hash: sha256:ecb1d5e99e6865ba9fc9e8670723d4919235d22a78d45be491df18d6fa09571d
target: qemu-system-riscv64 11.0.1 virt, 8 vCPU, 256M, TCG multi-thread
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 0d74c4e79ace4b8a82062ae492fe7a5c824ec266
samples: 25
max-ns: 1000000
p99-ns: 1000000
histogram-artifact: artifacts/rt/qemu-virt-rt-check.txt
```

RCU-sched lookup refresh (reference-host QEMU, CPUS=8): the current
RCU-sched worktree ran `rcu-lookup-measure` three times on the reference host.  The fast
lookup rows report batch-average cost per operation from 64 calls per sample,
not individual syscall tail latency.  This is lookup-cost attribution for
current-vs-old-SMR comparison and reduces QEMU/TCG clock-granularity artifacts
from the earlier one-call samples.  The detached create-return and child-start
rows remain unbatched because they are lifecycle paths, not lookup-only.  The
benchmark now pairs pid `0` self rows with explicit `getpid()` rows for
connection info/flags, scheduler-info, timer-info, clock-id, detached
thread-create, and joinable thread-create.  The detached thread-create return
rows cover `thread_create_r()` return while earlier detached children may still
be exiting; the child-start rows additionally wait until the new child reaches
its start routine and stores a flag.  The joinable create+join rows wait for the
child to return and for `thread_join()` to reap it, so they include teardown and
the thread RCU drain.
The old local macOS before/after runs remain historical debug data only; reference-host
is the benchmark source for the blocks below.  Remote IPC
global-state lifetime, timer object/vector lifetime, and stronger
scheduler-tail attribution remain separate residuals.

Same-host old-SMR baseline (reference-host QEMU, CPUS=8): clean `HEAD`
(`4fb57748`, old SMR backend) plus the paired lookup probe/wiring ran
`rcu-lookup-measure` three times from `/tmp/rtmux-smr-baseline`; artifact:
`/tmp/rtmux-smr-baseline/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log`.
Worst p99/max over the three old-SMR runs were: measurement overhead p99 0 us /
max 97.831 us; cap attach/detach p99 73.425 us / max 94.856 us; endpoint-cap
`MsgSend` p99 164.068 us / max 291.943 us; raw-coid `MsgSend` p99 164.306 us /
max 337.450 us; self `connect_server_info` p99 193.943 us / max 827.325 us;
explicit pid `connect_server_info` p99 73.206 us / max 577.156 us; self
`connect_flags` p99 72.118 us / max 76.268 us; explicit pid `connect_flags`
p99 72.943 us / max 82.293 us; current-thread scheduler query p99 71.000 us /
max 77.968 us; self scheduler-info p99 72.312 us / max 87.306 us; explicit pid
scheduler-info p99 72.706 us / max 82.156 us; explicit pid/tid scheduler
lookup p99 72.950 us / max 96.306 us; self scheduler set p99 72.412 us / max
75.300 us; explicit pid/tid scheduler set p99 70.237 us / max 77.975 us;
explicit pid/tid scheduler get+set p99 74.118 us / max 76.718 us; explicit pid
timer-info lookup p99 72.768 us / max 105.687 us; self timer-info lookup p99
72.887 us / max 86.756 us; self clock-id lookup p99 73.231 us / max 97.981 us;
explicit pid/tid clock-id lookup p99 73.400 us / max 86.306 us; self detached
thread-create return p99 14.1620 ms / max 22.4233 ms; explicit pid detached
thread-create return p99 13.8684 ms / max 20.6012 ms; self detached
thread-create child-start p99 13.1502 ms / max 26.0838 ms; explicit pid
detached thread-create child-start p99 14.3540 ms / max 22.8192 ms; self
joinable thread-create+join p99 14.6023 ms / max 19.1203 ms; explicit pid
joinable thread-create+join p99 14.0316 ms / max 20.9578 ms; self
post-child-store join path p99 4.5647 ms / max 7.3153 ms; explicit pid
post-child-store join path p99 4.9499 ms / max 9.3273 ms.  These are worst
per-run p99/max values from three 1000-sample runs, not an aggregate p99 over
all runs.

Same-host result after moving RCU-sched QS/waiting state into `pcpu`, using
relaxed polling with acquire confirmation in the wait loop and pre-wait peer
scan, acquire-confirming matching QS epochs in the grace-period wait loop,
rejecting the unsafe idle-thread quiescence shortcut, using exact timer-vector
lookup for non-search `timer_info` requests, using exact endpoint-cap lookup
for generated-cap `connect_server_info` requests, shortening the `connect_flags`
vec-slock section, adding explicit-self fast paths for process/thread lookup
kcalls, and removing a trial duplicate release fence from the QS publication
path.  The current refresh also includes the debugger
lookup lifetime conversion, the `sched_info(getpid())` self-pid bypass, and the
batched lookup probe, so no plain `lookup_pid()` sites remain under `kernel/ext`
or `kernel/mm`.  It also includes the generated-cap `connect_server_info`
validation-order fix, which proves the exact vector slot still names the pinned
connection before reading connection fields, and the `clock_id` self
pid/current-thread fast path plus foreign-thread `tthread_rcu` coverage.
The current refresh also validates `connect_flags` vector slots as
`TYPE_CONNECTION` objects before snapshotting the CLOEXEC bit and removes the
early-unpin endpoint-cap translation helper from the sibling detach path.
Detach now validates and removes the vector slot under the same `vec_slock`
critical section before releasing the generated endpoint-cap pin.
The generated endpoint-cap `MsgSend` / notification lookup helpers now also
validate the cap context against the current vector slot before unpinning.
The benchmark now reports a `measure-overhead` row for the same
`monotonic_ns()`/batch loop envelope, and both current and old-SMR baselines
carry it.  RCU-sched and old SMR remain mixed across the refreshed rows:
scheduler set/get+set, connection-info, cap attach/detach, `MsgSend`,
timer/clock tails, and thread-create lifecycle rows each have at least one
p99/max comparison that is noisy or favors old SMR.  Full RCU-sched superiority
is not proven.
Because the self and explicit-pid thread-create rows are close within each
backend, the miss is not explained by explicit pid lookup alone; it is broader
lifecycle/context-switch overhead.  The joinable create+join rows also favor old
SMR, so the miss remains after waiting for teardown and the thread RCU drain
rather than being only detached-exit overlap.  The post-child-store join rows
start timing after the child reaches its final user-space store, so they include
any remaining child return/kernel-exit scheduling plus join/reap work.  They
measure about 7.4-7.5 ms p99 on current RCU, narrowing but not eliminating the
remaining lifecycle miss.  The current RCU tree now also exposes a root-only,
benchmark diagnostic `thread_ctl()` snapshot of `thread_destroy()` phase totals.
In the latest reference-host 3-run refresh, each post-child-store stats row covered
exactly 1000 destroys and accumulated RCU-wait totals of 0.87-1.02 s, pin-wait
totals of 0.239-0.253 s, and `object_free()` totals of 1.33-1.66 s.  The same
rows show `object_free()` is mostly the cached soul-return path: self rows
returned only 61-63 objects to the heap and explicit-pid rows returned none.
The old-SMR baseline was not instrumented with this counter, so this split is
current-RCU attribution rather than a cross-backend phase comparison.
A later reference-host one-run refresh exposed and fixed a benchmark-stability bug in the
thread birth path: the temporary `thp->join` creation-handshake pointer is now
always cleared after optionally waking a `STATE_WAITTHREAD` creator, so the
subsequent join benchmark cannot mistake it for a real join waiter and return
`EBUSY`.  The rerun reported `thread-create-join-pid` p99 17.3204 ms / max
21.1301 ms.
The follow-up reference-host 3-run refresh passed the full `rcu-lookup-measure` gate after
that fix.  The fast lookup rows are mostly old-SMR-class, but the lifecycle rows
remain the dominant miss: worst current rows include `thread-create-return-self`
p99 19.5087 ms / max 27.9418 ms, `thread-create-return-pid` p99 19.2075 ms /
max 26.5442 ms, and `thread-create-join-self` p99 19.1095 ms / max 25.3899 ms.
A trial RISC-V pause hint in `tthread_wait_unpinned()` was rejected: one reference-host
run passed, but the required 3-run refresh stalled in run 2.  The original
compiler-barrier spin remains until a stronger pin-wait design is measured.
The next diagnostic split the same pin path into actual waits versus skipped
checks.  A reference-host CPUS=8 one-run refresh passed and reported
`pin-waited=0 pin-skipped=1000` for both post-child-store rows, so the pin-wait
nanoseconds in this benchmark are fixed check/timing overhead rather than live
`tthread_pin()` holder contention.
The next diagnostic split `object_free()` nanoseconds by heap-return versus
soul-cache-return.  Reviewer feedback moved the heap/cache decision into
`object_free_track_heap()`, so the split follows the actual allocator branch
rather than a pre-free prediction.  The benchmark stats wait now uses a
5-second guest monotonic deadline and prints the invalid snapshot before
failing; the previous fixed-yield loop flaked in run 2 of a reference-host 3-run gate.
The corrected reference-host CPUS=8 3-run gate passed.  Worst self-row cached
object-free time was 1.716315 s per 1000 destroys, and worst explicit-pid cached
object-free time was 1.757733 s per 1000 destroys.  Pin stats stayed
`pin-waited=0 pin-skipped=1000` in every row.  Together with the earlier count
split, this keeps heap retention off the critical path and points the lifecycle
miss at the cached thread-soul clear/relink path.  A no-clear or partial-clear
cache would need proof that every recycled `thread_t` field is initialized
before reuse.
Thread-destroy attribution is now opt-in.  `reset=1` enables the diagnostic,
`reset=2` disables it, and the normal destroy path uses plain
`rcu_sched_synchronize()` plus `object_free()` without timing reads,
busy-peer attribution, heap/cache tracking, or counter atomics.  The benchmark
disables stats after each attribution row so later lifecycle rows do not pay
diagnostic overhead.  The reference-host CPUS=8 3-run gate passed after this change.
Worst lifecycle p99 rows improved versus the previous recorded refresh:
`thread-create-return-self` 18.4575 ms, `thread-create-return-pid` 17.3712 ms,
`thread-create-join-self` 17.6863 ms, and `thread-create-join-pid` 17.6412 ms.
This removes benchmark-only overhead from later rows but does not close the
old-SMR lifecycle gap.
Busy-peer attribution now splits peers whose `pc_curthread` is `pc_idle_thp`
into an `idle` bucket before falling back to syscall buckets.  This is
diagnostic-only and does not reintroduce the rejected idle-thread quiescence
shortcut.  A reference-host CPUS=8 one-run gate passed and showed `idle=0` for both
post-child-store rows, with remaining busy peers still in `other` (`other=415`
self, `other=403` explicit pid).  The common wait source is therefore active
kernel work with no syscall snapshot, not peers sitting in the idle thread.
The next reference-host one-run diagnostic added non-syscall phase buckets using the
existing per-CPU syscall snapshot: dispatch, timer, fault, and privileged
kcall phases are now reported before the residual syscall/other buckets.
The same run also validates the benchmark cleanup fix that replaced the racy
stop-flag wakeup with an in-band stop message.  Command:
`CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420
--repeat 1 --keep-logs`; artifact:
`/tmp/rtmux-rcu-current/build/lkl-logs/rcu-lookup-measure-1.log`.  The self
row showed `busy-peer-sum=262` with `thread=1 msg=1 dispatch=1 other=259`;
the explicit-pid row showed `busy-peer-sum=262` with `msg=1 dispatch=3
other=258`.  The added phase stamps explain only a small minority of waits, so
the dominant lifecycle source remains active kernel work still reported as
`other`.
After reviewer feedback, the exit-side attribution clear was removed so a peer
cannot sample nonzero `in_kcall[]` after `pc_syscall` has already been reset
to `IN_KCALL_PHASE_NONE`.  The refreshed reference-host one-run gate passed again.
Artifact: `/tmp/rtmux-rcu-current/build/lkl-logs/rcu-lookup-measure-1.log`.
The self row showed `busy-peer-sum=222` with `dispatch=5 other=217`; the
explicit-pid row showed `busy-peer-sum=248` with `time=1 dispatch=9 other=238`.
The residual is therefore not only final-exit snapshot clearing; deeper phase
coverage is still needed before the lifecycle waits are explained.
The next reference-host CPUS=8 one-run refresh split that residual.  Explicit
`unstamped` accounting showed only a small entry-window contribution
(`unstamped=6/263` self, `unstamped=10/237` explicit pid).  Splitting base
syscall ranges then reduced residual `other` to zero and showed most samples in
privileged kcalls.  A targeted `__KSYS_PRIV_HEARTBEAT` bucket stayed zero, so
the roottask heartbeat is not the source.  Latest artifact:
`/tmp/rtmux-rcu-current/build/lkl-logs/rcu-lookup-measure-1.log`.  The self row
showed `busy-peer-sum=277` with `priv=254 heartbeat=0`; the explicit-pid row
showed `busy-peer-sum=268` with `priv=247 heartbeat=0`.  Reviewer feedback then
closed a stale-busy attribution window by acquire-confirming nonzero
`in_kcall[]` before recording a busy peer.  The refreshed reference-host one-run gate
passed with `busy-peer-sum=285 priv=260 heartbeat=0 other=0` for the self row
and `busy-peer-sum=262 priv=233 heartbeat=0 other=0` for the explicit-pid row.
The remaining lifecycle miss is therefore a privileged roottask/server kcall
family.
The next reference-host one-run split classified privileged kcalls by capability family
and split PA into alloc/free/zero sub-buckets.  Artifact:
`/tmp/rtmux-rcu-current/build/lkl-logs/rcu-lookup-measure-1.log`.  The self row
reported `busy-peer-sum=366`, `process=20`, `pa=331`, and
`alloc=0 free=0 zero=0`; the explicit-pid row reported `busy-peer-sum=295`,
`process=18`, `pa=268`, and `alloc=0 free=0 zero=0`.  The dominant lifecycle
wait source is therefore PA metadata/misc privileged work rather than
physical-page allocation, freeing, or zeroing.
That PA/privileged conclusion was later narrowed to attribution noise in the
S-mode `syscall_priv()` shortcut.  Node1 `/tmp/rtmux-rcu-priv-phase` passed
`scripts/check-rcu-sched.sh`, `make -j`, and a CPUS=8 3-run
`rcu-lookup-measure` gate after the shortcut was changed to stamp the same
precise private-call phase as the U-mode ECALL path.  In all three refreshed
post-child-store destroy rows, `priv=0`, `pa=0`, and the PA sub-buckets were
zero; waited peers were mostly `dispatch` and `thread`.  The remaining
lifecycle miss is therefore not PA metadata and still points at thread recycle
or dispatch/reap cost.
A one-run reference-host benchmark-isolation experiment stopped and joined the MsgSend
helper server before lifecycle rows.  Artifact:
`/tmp/rtmux-rcu-stop-server/build/lkl-logs/rcu-lookup-measure-1.log`.  It
removed actual RCU waits in the post-child-store stats rows (`rcu-waited=0`,
`busy-peer-sum=0`) but worsened p99 to 10.649 ms self and 10.9021 ms explicit
pid, so the patch was dropped.  The remaining lifecycle miss is skipped-RCU /
object-free / recycle cost, not the helper server being runnable.
Follow-up reference-host one-run diagnostic (same command) split
`thread_destroy()` RCU synchronization calls into actual grace-period waits and
pre-wait skips.  The self row waited 453/1000 calls and skipped 547/1000; the
explicit-pid row waited 402/1000 and skipped 598/1000.  That points at real
grace-period cost, not merely wrapper overhead on already-quiescent peers.
The follow-up diagnostic now also splits the same RCU synchronization time by
bucket.  A reference-host one-run refresh passed with shorter checked output lines after
the first long-line attempt was mangled by the console path.  The self row spent
679.971 ms in waited calls and 290.964 ms in skipped calls; the explicit-pid row
spent 617.712 ms waited and 287.052 ms skipped.  The next optimization target is
therefore twofold: reduce true grace-period wait frequency/cost first, and keep
the skipped path honest because its fences still account for about 0.29 ms per
1000 destroys in this probe.
A later RCU-sched cleanup removed the redundant full fence between
`rcu_sched_wait()` and clearing `pc_rcu_waiting`, while keeping the
post-enrollment Store-Load fence and the wait-loop completion fence.  Node1
`/tmp/rtmux-rcu-current` passed `scripts/check-rcu-sched.sh`, `make -Bj`, and
`CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420
--repeat 3 --keep-logs`.  Across the three refreshed runs, post-child-store
destroy rows reported only 2-20 actual RCU waits per 1000 destroys, but skipped
RCU time still stayed around 1.04-1.22 s per 1000 destroys and fast lookup tails
remained mixed.  This keeps the fence cleanup, but does not close the broader
RCU-over-SMR superiority claim.
A follow-up cleanup reordered the one-pass pre-wait scan to test
`in_kcall[] == 0` before loading waiter/alive state, saving acquire loads for
already-quiescent peers.  Node1 `/tmp/rtmux-rcu-current` again passed
`scripts/check-rcu-sched.sh`, `make -Bj`, and the same CPUS=8 3-run
`rcu-lookup-measure` gate.  Worst refreshed p99 rows included
`cap-attach-detach` 74.300 us, `msgsend-cap-roundtrip` 166.518 us,
`msgsend-coid-roundtrip` 171.518 us, and post-child-store destroy rows at
10.507-11.180 ms p99.  Actual RCU waits stayed low at 1-13 waits per 1000
post-child-store destroys in these runs.
A follow-up diagnostic split the PA privileged-call residual into info/init,
address-translation, and PQ metadata sub-buckets.  Node1
`/tmp/rtmux-rcu-pa-split` passed `scripts/check-rcu-sched.sh`, `make -Bj`, and
`CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420
--repeat 3 --keep-logs`.  The new PA sub-buckets were all zero in the refreshed
post-child-store rows.  Waited destroys stayed low: self rows waited 5, 18, and
9 times per 1000 destroys; explicit-pid rows waited 13, 11, and 8 times.  Busy
peer samples were mostly thread/dispatch/time rather than privileged PA work,
so the earlier PA-heavy one-run result is not a stable optimization target
without reproduction.
A later reference-host diagnostic split `rcu_sched_synchronize_detail()` into enrollment,
pre-wait peer scan, and post-scan timing.  `/tmp/rtmux-rcu-detail-split`
passed `scripts/check-rcu-sched.sh`, `make -j`, and `CPUS=8
scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 1
--keep-logs`.  For 1000 post-store destroys, the self row reported
`enroll-ns=139770000 scan-ns=190134000 post-scan-ns=102399000` with zero actual
RCU waits; the explicit-pid row reported
`enroll-ns=129027000 scan-ns=182472000 post-scan-ns=97356000` with zero waits.
The post-scan bucket includes advance/wait work when a busy peer exists and
branch/sample overhead otherwise.  The same rows still spent 1.276-1.372 s in
cached object-free, including 582 ms clearing cached objects, so the
remaining lifecycle gap is still a destroy/recycle problem rather than evidence
for weakening the accepted RCU fence contract.
A follow-up reference-host one-run diagnostic split `thread_destroy()` active-thread
scan time from the actual `object_free_track_heap()` call.  Node1
`/tmp/rtmux-rcu-active-split` passed `scripts/check-rcu-sched.sh`, `make -Bj`,
and `CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420
--repeat 1 --keep-logs`.  The self row reported `active-scan-ns=291900000`,
`object-free-ns=1185678000`, and 8 actual RCU waits per 1000 destroys; the
explicit-pid row reported `active-scan-ns=293004000`,
`object-free-ns=920112000`, and 6 actual RCU waits.  The active scan is now
visible but is not the dominant non-RCU destroy cost in this run.
A later grace-period batching experiment only joined an active epoch when the
goal was newer than the caller's post-unpublish epoch sample.  It passed a
reference-host one-run gate, but `cap-attach-detach` regressed to 451.725 us p99, so the
experiment was dropped.
A follow-up reference-host experiment removed the duplicate-looking waited-path fence at
the end of `rcu_sched_wait()`.  It passed a one-run gate but failed the required
3-run gate by timing out before the first destroy-stats row, so the experiment
was dropped and the helper-level fence remains part of the contract.
The next reference-host one-run diagnostic changed the pre-wait scan to return the count
of non-quiescent peer harts and recorded that in the post-child-store rows.  The
self row waited 440/1000 calls with `busy-peer-sum=446` and `busy-peer-max=2`;
the explicit-pid row waited 457/1000 calls with `busy-peer-sum=461` and
`busy-peer-max=2`.  Most waited destroys are therefore blocked by one peer hart,
not by broad system-wide non-quiescence.  The next attribution step should name
what that single peer is doing rather than start with a global batching scheme.
A follow-up reference-host one-run diagnostic buckets busy peers by syscall class at
enrollment using a per-CPU syscall snapshot, avoiding cross-hart `thread_t`
dereferences.  The self row showed `thread=0 msg=2 sched=0 time=0 other=406`;
the explicit-pid row showed `thread=0 msg=1 sched=0 time=0 other=414`.  This
narrows the common wait source to unattributed kernel/idle/unknown work rather
than the normal thread, scheduler, or time syscall buckets, with only a few
message-syscall samples in this run.
The paired `msgsend-cap-roundtrip` and `msgsend-coid-roundtrip` rows show the
remaining endpoint-cap `MsgSend` tail is close to the ordinary coid round-trip
tail, so the open work is general IPC/scheduler-tail attribution rather than a
standalone endpoint-cap lookup cost.
The paired scheduler-set rows show standalone self and explicit pid/tid
`__sched_set()` calls stay near the lookup overhead on both backends.  A later
same-policy/base-priority no-op short-circuit in `ksys_sched_set()` removes the
large current-RCU combined explicit pid/tid get+set spike seen in earlier
refreshes, but the row remains close enough to old SMR that it is not a broad
superiority proof.  Cap attach/detach also remains watched as run-noisy.
A refreshed accepted-tree reference-host gate then passed `scripts/check-rcu-sched.sh`,
`make -Bj`, and `CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure
--timeout 420 --repeat 3 --keep-logs` from `/tmp/rtmux-rcu-accepted`.  Fast
lookup rows were mostly old-SMR-class, while IPC and lifecycle tails remained
open.

The next reference-host refresh from `/tmp/rtmux-rcu-measure-fix` keeps the same RCU
kernel behavior but fixes the benchmark harness so post-child-store latency rows
run before enabling destroy attribution.  The gate passed `scripts/check-rcu-sched.sh`,
`make -Bj`, and `CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure
--timeout 420 --repeat 3 --keep-logs`.  The corrected latency rows still show
real lifecycle cost rather than instrumentation-only overhead:
`thread-join-post-store-self` p99 9.7129 ms / max 19.8616 ms and
`thread-join-post-store-pid` p99 8.9393 ms / max 28.4903 ms.  Destroy
attribution, collected in a separate stats-only pass, still reports only 5-25
actual RCU waits per 1000 destroys, while skipped RCU time reaches 1.209366 s
and cached object-free time reaches 1.216974 s per 1000 destroys.  The next
lifecycle work remains skipped-RCU/object recycle cost; embedded deferred
`thread_t` reclamation is still blocked on process/accounting lifetime and
`pc_curthread` proof, so do not paper over it with a dynamic callback allocation.

Thread-soul no-clear reset proof (reference-host QEMU, CPUS=8): the accepted
partial recycle fix marks `thread_souls` as `SOUL_NOCLEAR`, resets recycled
threads explicitly in `thread_create()`, and keeps non-thread objects that pass
through `thread_souls` on the old clear path.  Node1 `/tmp/rtmux-rcu-noclear`
passed `scripts/check-rcu-sched.sh`, `make -Bj`, and a final guarded
`rcu-lookup-measure` one-run after reviewer audit.  The stats-only destroy pass
now reports `thread-destroy-object-free-cache ... clear-ns=0` for both
post-child-store rows, with link time still visible (`122.508 ms/1000` self,
`102.606 ms/1000` explicit pid).  This does not close the lifecycle target:
the same run measured `thread-join-post-store-self` p99 9.8898 ms / max
16.9866 ms and `thread-join-post-store-pid` p99 10.9547 ms / max 19.7074 ms.
The create-side rows remain covered by the benchmark and must stay in the
comparison because reset cost moved from free to create.
A dead-zombie active-hart shortcut was rejected after the next reference-host trial:
checking only the dead thread's `runcpu` in the quiescence gate passed
`scripts/check-rcu-sched.sh`, `make -Bj`, and a CPUS=8 3-run
`rcu-lookup-measure` from `/tmp/rtmux-rcu-dead-hint`, but worsened the worst
post-child-store p99 to 11.1221 ms self / 11.0326 ms explicit pid and added a
`connect-flags-pid` p99 tail of 80.468 us.  Keep the full active-hart scan until
a replacement improves top-level lifecycle rows, not just the apparent scan
shape.
A follow-up experiment removed the diagnostic `thread_destroy_warn_active` scan
from the normal destroy path while keeping the stats-only diagnostic pass.
Node1 `/tmp/rtmux-rcu-no-normal-active-scan` passed `scripts/check-rcu-sched.sh`,
`make -Bj`, and `CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure
--timeout 420 --repeat 3 --keep-logs`, but it was dropped: the worst
`thread-join-post-store-self` p99 rose to 10.1907 ms and raw-coid `MsgSend` p99
rose to 180.456 us versus `/tmp/rtmux-rcu-measure-fix`.  The active scan is
therefore useful attribution, not the next standalone lifecycle optimization.
The next accepted diagnostic split cached `thread_souls` return into the
`memset()` clear and free-list relink portions, without changing normal
`object_free()` timing.  Node1 `/tmp/rtmux-rcu-cache-detail` passed
`scripts/check-rcu-sched.sh`, `make -Bj`, and `CPUS=8
scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3
--keep-logs`.  Across the stats-only rows, cached clear time was 555-909 ms per
1000 post-child-store destroys and cached relink time was 103-198 ms.  That
confirms zeroing dominates the cached return cost, but the no-clear shortcut is
not yet valid because `thread_create()` still relies on zeroed recycled fields
including `flags`, `join`, stack-union state, and wait/message scratch.
A narrower experiment then skipped only the `CPU_REGISTERS reg` portion during
the final `thread_destroy()` cache return, relying on the early register clear
in `thread_create()`.  Node1 passed the same CPUS=8 3-run gate, but the patch
was dropped: explicit-pid post-child-store p99 rose to 10.8246 ms, create+join
rows worsened, and cached clear time stayed high.  Register-frame skip is
therefore not the next lifecycle fix.
A second partial-clear experiment skipped the large `thread_t.args` union and
explicitly initialized the WAAA `exitfunc` field in `thread_create()`.  It also
passed the reference-host CPUS=8 3-run gate, but it was dropped: post-child-store p99
stayed around 10.0-10.8 ms, create+join rows still worsened, and cached clear
time remained high.  Partial skip of the obvious transient fields is not enough
to close the lifecycle gap; the next viable path needs either a complete
field-initialization proof for recycled `thread_t` objects or a different
reclamation design.
A no-wait RCU-sched pre-scan experiment kept the Store-Load fence before the
first peer scan, but deferred publishing `pc_rcu_waiting` until a busy peer was
observed.  Node1 `/tmp/rtmux-rcu-cache-detail` passed
`scripts/check-rcu-sched.sh`, `make -j`, and `CPUS=8
scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3
--keep-logs`.  The best signal was narrow: skipped-RCU time fell from the
earlier `/tmp/rtmux-rcu-measure-fix` peak of 1.209366 s per 1000 self
post-store destroys to 1.146432 s, but post-store p99 was not better than the
measurement-fix baseline and lifecycle remained object-recycle dominated.  The
patch was dropped; keep the simpler publish-then-fence contract until a
no-wait fast path improves top-level latency rows, not just attribution.
A kernel `memset()` 64-byte unroll experiment then targeted the cached
thread-soul clear path without changing lifecycle semantics.  Node1
`/tmp/rtmux-rcu-cache-detail` passed `scripts/check-rcu-sched.sh`, `make -j`,
and the CPUS=8 3-run `rcu-lookup-measure` gate.  Some clear-time samples fell
to roughly 503-693 ms per 1000 cached returns, but top-level lifecycle rows
still lost to the old-SMR baseline and `msgsend-cap-roundtrip` regressed in the
first run to p99 187.475 us.  The patch was dropped; broad `memset()` tuning is
not enough to claim RCU lifecycle superiority.
A no-clear-on-free experiment then moved full `thread_t` zeroing to
`thread_create()` and skipped cached `thread_souls` clear on return.  After a
forced reference-host `make -Bj`, `/tmp/rtmux-rcu-alloc-clear` failed the first
`rcu-lookup-measure` run's cache-clear invariant and still reported
`thread-join-post-store-self` p99 10.9748 ms.  The patch was dropped; a future
reset proof must either keep explicit cache-return accounting meaningful or
replace that benchmark invariant with a stronger one.
The accepted tree was then refreshed again from `/tmp/rtmux-rcu-cache-detail`
after restoring the baseline kernel `memset()`.  It passed
`scripts/check-rcu-sched.sh`, `make -j`, and `CPUS=8
scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3
--keep-logs`.  Worst current-vs-old-SMR rows in the saved reference-host logs:
`msgsend-cap-roundtrip` p99 158.750 us / max 277.981 us versus old SMR
164.068 us / 291.943 us, `msgsend-coid-roundtrip` p99 165.950 us / max
287.193 us versus old SMR 164.306 us / 337.450 us,
`connect-server-info-pid` p99 72.456 us / max 76.643 us versus old SMR
73.206 us / 577.156 us, and `sched-info-pid` p99 72.531 us / max 83.856 us
versus old SMR 72.706 us / 82.156 us.  The blockers remain clear:
`cap-attach-detach` had a noisy current spike at p99 514.056 us / max
1.679956 ms versus old SMR 73.425 us / 94.856 us, `timer-info-pid` spiked to
p99 131.756 us / max 1.026375 ms versus old SMR 72.768 us / 105.687 us, and
lifecycle still lost heavily (`thread-join-post-store-self` p99 10.6712 ms
versus old SMR 4.5647 ms; explicit pid p99 9.9363 ms versus 4.9499 ms).  This
keeps the RCU-over-SMR claim open and points the next runtime work at
thread-soul recycle/reset proof rather than more RCU fence tuning.
A follow-up harness refinement raised the fast-row batch size from 16 to 64,
leaving lifecycle rows at batch 1.  Node1 `/tmp/rtmux-rcu-final-rerun` then
passed `scripts/check-rcu-sched.sh`, `make -j`, and `CPUS=8
scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3
--keep-logs` with the accepted `rcu_read_held()` cleanup, conservative RCU
fences, and pinned batch-64 oracle.  The earlier fast-row spikes were reduced
under the batch-64 harness: worst `cap-attach-detach` was p99 23.659 us / max
57.373 us, and worst `timer-info-pid` was p99 19.384 us / max 31.142 us.  The
remaining miss is still lifecycle: worst `thread-join-post-store-self` p99
10.3543 ms / max 18.1073 ms and explicit-pid p99 11.5602 ms / max 17.7206 ms
remain above old SMR's 4.5647 ms / 7.3153 ms and 4.9499 ms / 9.3273 ms rows.
A later one-entry per-CPU `thread_souls` side-cache trial is rejected despite
passing static/build checks on the reference host: the first CPUS=8 `rcu-lookup-measure` run
reported `object-free-heap=849 cache=151`, so the side cache changed allocator
retention semantics instead of preserving the benchmark invariant.  Future
thread recycle work must keep returned souls visible to the normal
`soulp->next`/`total`/`newmin` accounting or prove a replacement invariant.
Two smaller current-tree retries were also rejected by one-run reference-host gates:
dropping the normal-path active-thread diagnostic scan worsened post-store p99
to 11.0915 ms self / 10.9509 ms pid, and a relaxed zero fast path for
`pin_count` worsened it to 10.8479 ms self / 11.0573 ms pid.  The remaining
lifecycle work is not a single skipped diagnostic scan or pin acquire load.
The follow-up claim-mode attribution in `/tmp/rtmux-rcu-claim-split` reported
`active=1000 reserved=0` for both post-child-store rows.  The measured miss is
therefore live child self-destroy after the parent sees the final user-space
store, not mostly parent-side dead-zombie reap.
The next reference-host split (`/tmp/rtmux-rcu-join-wake`) measured the live
self-destroy path from `thread_destroy()` entry to `ready(joiner)`.  Both
post-store rows reported `thread-destroy-join-wake count=1000`, so the owned
join wake is reached in every sample.  The same stats pass reported about 40 s
total join-wake time per 1000 samples, or about 40 ms/sample, while the
separate measured rows remained near 4 ms p50 and 11 ms p99.  Treat this as an
attribution hook, not a direct latency comparison: it does not rule out
post-`ready(joiner)` dispatch delay or inline teardown as parent-visible cost.
Deferred `call_rcu()` can still reduce writer/exit cleanup latency, but this
benchmark needs a same-run or post-ready scheduling split before that is the
defensible fix.
The follow-up post-ready split (`/tmp/rtmux-rcu-post-ready`) reported
`thread-destroy-join-post-ready count=1000` for both post-store rows.  The
stats-only totals were 3.76767 s self and 3.55515 s explicit pid per 1000
samples, while the measured rows had p50 around 3.9 ms and p99 around
10.6-10.8 ms.  This stats pass is still instrumentation-heavy, but it identifies
post-`ready(joiner)` inline teardown as the next credible optimization target
for a deferred reclaim/handoff prototype.
The refinement gate for that prototype is intentionally narrow.  A generic
allocation-backed `call_rcu()` queue is still rejected for kernel hot paths; the
first candidate is a `thread_t`-embedded post-ready handoff for live self-reap.
It must enqueue only after lookup invalidation, leave exactly one deferred
worker responsible for `vector_rem`, preserve the existing RCU grace-period wait
and `tthread_wait_unpinned(thp)` wait for explicit `tthread_pin()` users, wait
until no hart still names the old thread as `pc_curthread`, and keep the owning
process pinned through `object_free(prp, &thread_souls, thp)` and any
last-thread notification.  Parent/joiner-side zombie handoff can be revisited
after this live path is measured, because the claim-mode split showed these
post-store samples are active self-destroys.  Expedited IPI grace periods are a
separate optimization gate: specify bounded receiver work in
`docs/smp-contract.md`, then benchmark reference-host QEMU p99 and RT-core interference
before keeping it.
A follow-up attempt extracted the post-ready tail into a standalone
`thread_destroy_finish()` helper as an intended neutral bridge toward that
handoff.  It passed local static/build gates, but reference-host
`/tmp/rtmux-rcu-finish-helper` hung after the welcome banner and never reached
the `RTMux rcu-lookup-measure: BEGIN` marker.  A clean `HEAD` control from
`/tmp/rtmux-head-rcu-check` passed the same CPUS=8 one-run gate, so the helper
extraction is rejected.  The next prototype must carry the actual handoff
semantics and prove boot-marker progress on the reference host, not only compile.
The broader async API remains staged: a generic `call_rcu(struct rcu_head *,
void (*func)(struct rcu_head *))` interface is appropriate only after a first
embedded-node user proves the lifetime rules.  For the measured lifecycle miss,
that means a `thread_t` self-reap handoff before any process/joiner reap queue:
enqueue after `ready(joiner)`, drain from a bounded utility worker on a non-RT
hart, and keep the synchronous RCU/pin/free tail out of the exiting thread.
Expedited grace periods, sleeping RCU waits, and exponential spin backoff are
separate optimization gates: expedited IPIs need a bounded receiver-side action
contract, sleeping waits need a peer-QS-publish wake source and sleep-safe
caller proof, and backoff must preserve the existing relaxed-probe plus
acquire-confirmation memory-ordering shape in `rcu_sched_wait()`.
A clean `HEAD` refresh (`924a26d7`) on the reference host from
`/tmp/rtmux-rcu-accepted-refresh` passed `scripts/check-rcu-sched.sh`,
`make -j`, and `CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure
--timeout 420 --repeat 3 --keep-logs` after an earlier third-run control
timeout before the benchmark marker did not reproduce.  The current shape is
unchanged: fast lookup rows are mostly old-SMR-class, while lifecycle remains
the blocker.  The 3-run post-child-store rows reported worst self p99
11.2816 ms / max 19.7200 ms and worst explicit-pid p99 10.9835 ms / max
15.3396 ms.  Stats still show live self-destroy (`active=1000 reserved=0`), no
pin waits, only 0-2 actual RCU waits per 1000 destroys, and post-ready inline
work of 3.742710-3.846282 s self / 3.498873-3.559143 s explicit pid per 1000
samples.
A direct `thread_t` idle-drain prototype was then measured and dropped.  It
kept the stats path inline, queued normal live self-reap after `ready(joiner)`,
and let `cpu_idle()` drain queued threads before the next dispatch while
holding a process pin and preserving the RCU/pin/free order.  Local
`git diff --check`, `scripts/check-rcu-sched.sh`, and `make -j` passed, and
reference-host `/tmp/rtmux-rcu-defer` passed a CPUS=8 one-run `rcu-lookup-measure`
gate.  The target rows regressed instead of improving: self post-child-store
p99/max rose to 10.9967 ms / 31.6662 ms, and explicit-pid rose to 11.1620 ms /
22.1563 ms.  The patch was reverted; a useful handoff needs a different
scheduling point or worker policy, not this idle-before-next-dispatch drain.
A remote-only variant was also measured and dropped.  It kept the direct source
hart out of the drain path by enqueueing live self-reap after `ready(joiner)`
and allowing only a different idle hart to finish `vector_rem`,
`rcu_sched_synchronize()`, pin wait, `object_free()`, and last-thread
notification.  Local `git diff --check`, `scripts/check-rcu-sched.sh`, and
`make -Bj` passed after the embedded fields were moved to the documented
`thread_t` tail.  Node1 `/tmp/rtmux-rcu-remote-defer` passed a CPUS=8 one-run
`rcu-lookup-measure`, but target rows regressed again: self post-child-store
p99/max rose to 14.1052 ms / 23.0319 ms, and explicit-pid rose to 12.1347 ms /
28.1117 ms.  The patch was reverted; this remote-idle handoff prototype is
negative evidence, not a broad proof against deferred reap.  A future handoff
still needs a bounded owner/worker policy that avoids queueing and dispatch
tail inflation.
The next attribution split keeps the normal measured path unchanged and adds
stats-only post-ready buckets for vector removal, CPU destroy-hook cost, and
thread-name cleanup.  Node1 `/tmp/rtmux-rcu-post-ready-detail` passed
`scripts/check-rcu-sched.sh`, `make -Bj`, and a CPUS=8 one-run
`rcu-lookup-measure` gate with the tightened oracle.  The run reported
`thread-join-post-store-self` p99 11.2465 ms / max 18.8509 ms and
`thread-join-post-store-pid` p99 11.2163 ms / max 19.5578 ms.  In the stats
pass, post-ready inline totals were 4.317531 s self / 4.083654 s explicit pid
per 1000 samples; vector removal accounted for 0.661428 s / 0.667737 s,
CPU destroy-hook cost for 0.218634 s / 0.215883 s, and thread-name cleanup for
zero in both rows.  The remaining handoff target is therefore the broader
post-ready RCU/free/accounting tail, not name cleanup or vector removal alone.
An asynchronous `thread_t` handoff remains constrained to an embedded-node SPSC
queue, drained by a bounded utility/non-RT worker.  The exiting child may
enqueue itself only after the joiner has been readied; the worker owns the
synchronous tail, including `rcu_sched_synchronize()`,
`tthread_wait_unpinned(thp)`, `object_free()`, and last-thread notification.
The owning `process_t` must remain pinned until that tail completes.
RT-aware sleeping grace-period waits and expedited targeted IPIs remain separate
contracts: a waiter may spin briefly with `rcu_cpu_relax()` and then yield or
sleep only from sleep-safe contexts, with wakeup driven by peer QS publication;
an expedited IPI may target only harts that are still non-quiescent for the
goal epoch, and must exclude isolated RT harts already executing in U-mode.
A minimal S-mode reaper-worker prototype was also rejected before
benchmarking: it passed local `git diff --check`, local `make -j`, reference-host
`scripts/check-rcu-sched.sh`, reference-host `make check-rt-budgets`, and reference-host full
`make -j`, but CPUS=8 QEMU failed before `RTMux rcu-lookup-measure: BEGIN`.
The fault resolved to `thread_reaper_wait()` entering `unready_release()` with
`pc_curthread` NULL on CPU 7.  The patch was reverted; the next async handoff
must prove the S-mode worker dispatch/active-thread invariant before using
`unready_release()` as the worker sleep mechanism.
A narrower worker-only trial then removed all reclaim handoff logic and only
checked the entry invariant before sleeping.  It passed the same local and
reference-host build/static gates, but CPUS=8 QEMU again failed before the benchmark
marker because the worker entered on CPU 7 with
`get_active_thread(get_cpunum()) == NULL`.  This pins the remaining prerequisite
on kernel-worker bootstrap/dispatch binding, not on the reclaim queue.
(The helpers named below, `unready_release_and_exit()`, `kernel_thread_create()`
and `kernel_thread_checkpoint()`, were later removed: no live worker used them.)
The immediate sleep-side fix is now explicit: S-mode workers must not call the
kcall-path `unready_release()` and keep executing after it changes
`pc_curthread`.  `unready_release_and_exit()` performs the same release handoff,
then stamps dispatch context and enters `kernel_exit()` immediately.  The helper
is a prerequisite for the next RCU reaper worker attempt; it is not itself a
handoff policy or latency win.
The matching bootstrap prerequisite is now explicit too:
`kernel_thread_create()` constructs S-mode utility workers without the U-mode
`thread_create()`/WAAA path and queues them through `ready()` so the existing
idle/dispatch path owns the `pc_curthread` binding.  This helper is unused by
RCU reclamation so far, so it is not a runtime latency change; the next measured
slice must wire the bounded post-ready reaper handoff and rerun the CPUS=8
`rcu-lookup-measure` gate.
A first runtime handoff using that constructor was measured and rejected.  The
patch queued non-stats live self-reap after a normal joiner wake and let a
bounded S-mode worker perform `vector_rem`, `rcu_sched_synchronize()`,
`tthread_wait_unpinned()`, active-thread confirmation, `object_free()`, and
last-thread notification.  Local static/build gates and reference-host static/build gates
passed, and CPUS=8 `rcu-lookup-measure` reached the benchmark marker, but the
run crashed in the lifecycle section.  The first version crashed because
`vector_rem(&prp->threads, tid)` returned NULL in the worker; the narrowed
normal-join-only variant still crashed with a recursive trap during crash dump.
The runtime handoff was reverted.  The next attempt needs a slot-ownership proof
for the flagged thread-vector entry after `ready(joiner)`, not only a worker
bootstrap proof.  After the revert, reference-host `/tmp/rtmux-rcu-reclaim` passed
`scripts/check-rcu-sched.sh`, `make check-rt-budgets`, full `make -j`, and a
CPUS=8 one-run `rcu-lookup-measure` smoke.
A narrower post-vector-removal worker was also measured and rejected.  That
patch left `vector_rem()`, CPU hook, and name cleanup inline, then queued only
the RCU/pin/active-scan/free/notification tail to the constructor-backed S-mode
worker.  It passed local and reference-host static/build gates, and CPUS=8
`rcu-lookup-measure` reached the benchmark marker, but the first lifecycle
section crashed with the worker itself active (`tid=8 pid=1`) at `sepc=0` /
load fault.  The runtime handoff was reverted.  Future worker work must prove
S-mode worker resume/trap-frame semantics across repeated `kernel_exit()` and
sleep cycles before reclaim work is delegated to it.
The resume blocker is now pinned by inspection rather than only by crash
signature.  RISC-V U-mode traps save directly into `thp->reg`, while S-mode
traps save to a transient stack frame and return from that frame.  A kernel
worker that calls `kernel_exit()` after its initial dispatch has no refreshed
`thp->reg` continuation unless a cooperative save step writes the current `pc`,
`sp`, and preserved registers first.  The RCU-sched checker therefore keeps
`kernel_thread_create()` unused outside its declaration and definition until
that continuation primitive exists and passes the required CPUS=8
`rcu-lookup-measure` gate.
`kernel_thread_checkpoint(CPU_REGISTERS *)` is now the minimal continuation
primitive.  It saves the current S-mode call continuation into the worker's
saved register frame and arranges for the restored path to return `1` from the
checkpoint call.  No reclaim worker uses it yet; the checker still rejects live
`kernel_thread_create()` call sites until the first user is wired and measured.
The first checkpointed worker handoff is now measured and accepted as a
correctness-safe improvement, but not as an RCU-over-SMR win.  The non-stats
joined teardown path keeps join wake, `vector_rem()`, CPU hook cleanup, and name
cleanup inline, then queues the RCU/pin/no-active/free/last-process-notify tail
to a single S-mode worker.  The worker uses
`kernel_thread_checkpoint(&self->reg)` before sleeping through
`unready_release_and_exit()`, so repeated S-mode sleep/resume no longer restores
stale constructor state.  Node1 `/tmp/rtmux-rcu-checkpoint-reclaim` passed
`scripts/check-rcu-sched.sh`, `make check-rt-budgets`, full `make -j`, and the
required CPUS=8 three-run `rcu-lookup-measure` benchmark.  The target p99 ranges
were self 8.3238-8.9161 ms and explicit pid 9.4647-10.5513 ms.  That is better
than the current RCU control, but the old-SMR baseline remains lower at
4.7679-4.9702 ms self and 3.5017-4.8401 ms explicit pid.
Broader parent-side zombie handoff is rejected for now.  The
`thread-join-post-store-*` benchmark waits for the child to publish `done`
before timing `thread_join()`, so the timed path is usually the parent reaping a
`STATE_DEAD` joinable child and has no live `join_woke` event.  An uncapped
version exhausted available `thread_souls` before the later thread-create rows;
a capped inline-fallback version avoided that failure but still timed out before
PASS and worsened the target p99.  The live worker remains limited to the
measured `join_woke` path.
That restored live path was revalidated on the reference host
`/tmp/rtmux-rcu-joinwoke-final` with `scripts/check-rcu-sched.sh`,
`make check-rt-budgets`, full `make -j`, and the required CPUS=8 three-run
`rcu-lookup-measure` benchmark.  Target p99 ranges were self
7.1874-10.6146 ms and explicit pid 7.1389-9.0321 ms.
The read-side hot lookup helper API was then narrowed from the generic
argument-taking wrapper to explicit `rcu_sched_read_lock()` /
`rcu_sched_read_unlock()` in `lookup_pid_rcu()` and
`lookup_rcvid_open/release()`.  Node1 `/tmp/rtmux-rcu-read-api` passed
`scripts/check-rcu-sched.sh`, `make check-rt-budgets`, full `make -j`, and
`CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420
--repeat 3 --keep-logs`.  Selected p99 ranges were `msgsend-cap-roundtrip`
72.840-74.365 us, `msgsend-coid-roundtrip` 68.007-72.156 us,
`connect-server-info-pid` 18.196-112.225 us, `connect-flags-pid`
17.845-18.940 us, `sched-pid-tid` 18.006-80.634 us, `timer-info-pid`
16.960-18.179 us, `clock-id-pid-tid` 18.043-18.160 us,
`thread-join-post-store-self` 8.5010-10.6887 ms, and
`thread-join-post-store-pid` 9.2620-10.8251 ms.  This is API migration
evidence, not a new RCU-over-SMR superiority claim.
A follow-up reference-host run from `/tmp/rtmux-rcu-post-notify` added a separate
last-thread-notification post-tail bucket to the same detail row and passed
`scripts/check-rcu-sched.sh`, `make -j`, and a CPUS=8 one-run
`rcu-lookup-measure` gate.  The measured rows still showed live child
self-destroy (`active=1000 reserved=0`) with no pin waits, and both
post-ready detail rows reported `notify-ns=0`.  The self row was p99/max
11.0708 ms / 28.9007 ms with 4.161300 s/1000 post-ready work; the explicit-pid
row was p99/max 10.7556 ms / 15.8703 ms with 3.803754 s/1000 post-ready work.
This removes last-process notification from the current culprit set; the next
handoff prototype should still target the RCU/free/accounting tail.  Subtracting
the named RCU, pin, active-scan, object-free, vector, CPU-hook, and name buckets
from `thread-destroy-join-post-ready` leaves about 0.453366 s/1000 self and
0.405435 s/1000 explicit-pid post-ready residual.  The benchmark now prints that
subtraction directly as `thread-destroy-post-ready-residual`; `notify-ns` stays
in the row as a separate post-tail bucket rather than part of the post-ready
subtotal.  That residual is the next small attribution target before a larger
worker/handoff change.
A follow-up reference-host run from `/tmp/rtmux-rcu-residual` made that subtraction an
explicit benchmark row and passed `scripts/check-rcu-sched.sh`,
`make check-rt-budgets`, full `make -j`, and a CPUS=8 one-run
`rcu-lookup-measure` gate.  The self row reported p99/max 9.1320 ms /
16.8815 ms, `thread-destroy-join-post-ready` 4.610049 s/1000,
`thread-destroy-post-ready-residual named-ns=4154508000`, and
`residual-ns=455541000`.  The explicit-pid row reported p99/max 10.0542 ms /
20.3571 ms, `thread-destroy-join-post-ready` 3.902211 s/1000,
`named-ns=3499680000`, and `residual-ns=402531000`.  `notify-ns=0` remained
true for both rows.  This closes the residual-attribution slice but not the
lifecycle regression; the next runtime change still needs to move or reduce the
RCU/free/accounting tail with a bounded non-RT handoff.
A clean reference-host refresh from `/tmp/rtmux-goal-clean` passed
`scripts/check-rcu-sched.sh`, `make check-rt-budgets`, full `make -j`, and
three independent CPUS=8 `rcu-lookup-measure` runs saved as
`build/lkl-logs/rcu-lookup-measure-independent-{1,2,3}.log`.  A single
`--repeat 3` wrapper attempt timed out on the second boot before the benchmark
marker, while fresh independent single runs passed; the timeout is treated as
runner/startup instability, not an RCU measurement failure.  The refreshed rows
match the accepted residual conclusion: the cited IPC rows remain in range, with
`msgsend-cap-roundtrip` p99 73.248-87.043 us and `msgsend-coid-roundtrip` p99
73.553-73.784 us, but several scalar lookup rows still show QEMU-tail spikes
and lifecycle still misses old SMR.  `thread-join-post-store-self` p99 was
10.3342-12.6939 ms and `thread-join-post-store-pid` p99 was 8.9150-10.9082 ms.
Post-ready residual stayed about 0.425838-0.443658 s/1000 self destroys and
0.403293-0.421500 s/1000 explicit-pid destroys, with `notify-ns=0`; the next
runtime target remains bounded non-RT handoff of the RCU/free/accounting tail.
A follow-up reference-host refresh from `/tmp/rtmux-rcu-bench` after removing the
writer-side `synchronize_rcu(rcu_t *)` compatibility wrapper passed
`scripts/check-rcu-sched.sh`, full `make -j`, and
`CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420
--repeat 3 --keep-logs`.  The kept logs are
`build/lkl-logs/rcu-lookup-measure-{1,2,3}.log`.  The selected current-RCU rows
remained in the same noisy QEMU class: `msgsend-cap-roundtrip` p99 was
72.903-76.632 us, `msgsend-coid-roundtrip` p99 was 75.209-77.123 us,
`thread-join-post-store-self` p99 was 9.7439-11.9247 ms, and
`thread-join-post-store-pid` p99 was 9.5810-12.5712 ms.  Post-ready residual
was 0.493908-0.527160 s/1000 self destroys and 0.432303-0.463542 s/1000
explicit-pid destroys, with `notify-ns=0`.  This run refreshed current-RCU
evidence only; old-SMR baseline comparison was not rerun for the API cleanup.
The old-SMR baseline was then rerun on the reference host from `/tmp/rtmux-smr-baseline`
with only the userland benchmark batch pinned to 64 and the later in-band
server-stop benchmark cleanup applied to that baseline copy; the kernel backend
remained `typedef smr_t rcu_t` with `smr_enter`/`smr_exit`/`smr_synchronize`.
`CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420
--repeat 3 --keep-logs` passed with logs in
`build/lkl-logs/rcu-lookup-measure-{1,2,3}.log`.  Fast rows stayed mixed:
current RCU `msgsend-cap-roundtrip` p99 72.903-76.632 us versus old SMR
72.017-73.389 us, and current RCU `msgsend-coid-roundtrip` p99
75.209-77.123 us versus old SMR 68.171-75.518 us.  The lifecycle miss remains
the clear blocker: current RCU `thread-join-post-store-self` p99
9.7439-11.9247 ms versus old SMR 4.7679-4.9702 ms, and current RCU
`thread-join-post-store-pid` p99 9.5810-12.5712 ms versus old SMR
3.5017-4.8401 ms.  Do not claim RCU-over-SMR superiority until the live
self-destroy post-ready tail is moved or reduced and this same-host comparison
passes.
An SMR-inspired explicit-reader-depth skip was tried and rejected.  The patch
added a per-hart `pc_rcu_depth` counter to `rcu_read_lock()`/`rcu_read_unlock()`
and made `rcu_sched_synchronize()` skip peers with zero explicit read depth.
Local `git diff --check`, `scripts/check-rcu-sched.sh`, `make -Bj`, `make
check-rt`, and `make check-rt-budgets` passed, and reference-host
`scripts/check-rcu-litmus.sh` plus `scripts/check-rcu-sched.sh` passed.  The
required reference-host CPUS=8 `rcu-lookup-measure` gate then timed out twice before the
benchmark BEGIN marker after `/sbin/init` spawned, so the runtime change was
reverted and no latency rows from that experiment are accepted.
The same cleanup removed an unaccepted grace-period batching experiment and
restored direct `rcu_sched_advance()` plus `rcu_sched_wait(goal)` for every
non-skipped synchronize.  The cleaned current tree passed reference-host
`scripts/check-rcu-litmus.sh`, `scripts/check-rcu-sched.sh`, CPUS=8
`rt-check`, and `CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure
--timeout 420 --repeat 3 --keep-logs`.  The kept logs are
`build/lkl-logs/rcu-lookup-measure-{1,2,3}.log`.  Current-RCU p99 ranges were
`msgsend-cap-roundtrip` 77.593-80.150 us, `msgsend-coid-roundtrip`
74.615-77.175 us, `thread-join-post-store-self` 10.2921-10.9789 ms, and
`thread-join-post-store-pid` 10.7374-11.4541 ms.  Post-ready residual was
0.455013-0.500223 s/1000 self destroys and 0.417768-0.452007 s/1000
explicit-pid destroys; the old-SMR lifecycle baseline is still faster.
The next runtime change promotes the former non-fatal `FREED-ACTIVE` scan to a
bounded `thread_destroy_wait_inactive()` gate before `thread_souls` reuse: after
the RCU grace period and explicit `tthread_pin()` drain, the destroyer waits
until no remote hart still publishes the victim in `pc_curthread`, acquire-loads
the peer `in_kcall` state for diagnostics, and sends `IPI_RESCHED` while
waiting.  This active-scan bucket is now a correctness gate, not only a
diagnostic counter.  Node1 `/tmp/rtmux-rcu-activewait` passed
`scripts/check-rcu-sched.sh`, full `make -j`, and
`CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420
--repeat 3 --keep-logs`.  Current-RCU p99 ranges were
`msgsend-cap-roundtrip` 73.310-79.651 us, `msgsend-coid-roundtrip`
69.887-74.615 us, `thread-join-post-store-self` 8.3058-11.4702 ms, and
`thread-join-post-store-pid` 9.4195-10.9440 ms.  Post-ready residual was
0.485808-0.494787 s/1000 self destroys and 0.434838-0.515400 s/1000
explicit-pid destroys, with `notify-ns=0`; the old-SMR lifecycle baseline is
still faster.
The historical records below are retained from the earlier
`/tmp/rtmux-rcu-measure-fix` accepted measurement-fix run.  They are intentionally
plain text, not current `rt-budget` blocks: they used batch 16 and predate the
batch-64 oracle.  Regenerate this block set before using it as the current
budget baseline.

```text
class: RCU measurement overhead batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 88818
p99-ns: 0
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU cap attach-detach lookup batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 85125
p99-ns: 73593
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU endpoint-cap MsgSend round trip batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 307543
p99-ns: 175581
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU raw-coid MsgSend round trip batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 266350
p99-ns: 175312
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU self connect-server-info lookup batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 645768
p99-ns: 192693
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid connect-server-info lookup batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 137437
p99-ns: 73368
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU self connect-flags lookup batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 89606
p99-ns: 73606
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid connect-flags lookup batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 80056
p99-ns: 72487
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU current-thread scheduler query batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 89406
p99-ns: 72937
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU self scheduler-info query batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 78162
p99-ns: 71375
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid scheduler-info query batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 83800
p99-ns: 72081
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid/tid scheduler lookup batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 85975
p99-ns: 72606
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU self scheduler set batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 106662
p99-ns: 71343
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid/tid scheduler set batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 73231
p99-ns: 70531
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid/tid scheduler get+set batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 96993
p99-ns: 73412
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid timer-info lookup batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 515631
p99-ns: 192612
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU self timer-info lookup batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 452400
p99-ns: 72231
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU self clock-id lookup batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 1217493
p99-ns: 71825
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid/current-thread clock-id lookup batch-average
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 16
max-ns: 578281
p99-ns: 72493
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU self detached thread-create return
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 1
max-ns: 21318800
p99-ns: 15989500
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid detached thread-create return
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 1
max-ns: 26062200
p99-ns: 16347200
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU self detached thread-create child-start observed
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 1
max-ns: 24486400
p99-ns: 16843300
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid detached thread-create child-start observed
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 1
max-ns: 23482800
p99-ns: 17411600
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU self joinable thread-create plus join
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 1
max-ns: 29690200
p99-ns: 18754800
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid joinable thread-create plus join
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 1
max-ns: 21808500
p99-ns: 17458700
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU self post-child-store thread join path
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 1
max-ns: 19861600
p99-ns: 9712900
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

```text
class: RCU explicit pid post-child-store thread join path
command: CPUS=8 scripts/qemu-regress.sh --mode rcu-lookup-measure --timeout 420 --repeat 3 --keep-logs
config-hash: sha256:83c37aa9911f58ef14bc3f121597c70c49e2ed432d07973b60a1408bbae6603d
target: qemu-system-riscv64 8.2.2 virt, 8 vCPU, 256M, TCG multi-thread
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: 4fb57748+rcu-sched-dirty
runs: 3
samples: 1000
batch: 1
max-ns: 28490300
p99-ns: 8939300
histogram-artifact: /tmp/rtmux-rcu-measure-fix/build/lkl-logs/rcu-lookup-measure-{1,2,3}.log
```

### Spawn image read

A spawn's image is read by roottask's loader (`elf_load`,
`servers/roottask/sys/loader-elf.c`) with `_IO_READ` messages to the server
behind the file: the executable, then its interpreter (`/lib/ld.so.1`). The
`loader.images`, `loader.image_msgs` and `loader.image_msgs_max` keys of
`/sys/kstats` (docs/kstats.md) count the loads and their messages, and
`spawn-storm` prints them after its storm. Every executable in the boot cpio
has two PT_LOADs and no PT_NOTE, and the interpreter four PT_LOADs. A PT_NOTE
that lies within the first 1 KiB of the image (where a linker puts the notes,
right after the program headers) is taken from the header read; one further
out costs one more message.

The boot cpio (`cpiofs`, in roottask) replies to a read with the whole range
asked for, so the count does not depend on the image's size: the 210 KiB
toolbox (`/bin/cat`, 202 KiB of text) and the 790 KiB `syscall_testing` cost
the same. The baseline read the ELF header, the program headers and each
PT_LOAD with one message apiece: 1 + 1 + 2 for the executable and 1 + 1 + 4
for the interpreter, 10 per spawn. The loader now reads the first 1 KiB of
each image, which holds the ELF header and the program headers, with one
message, and all PT_LOADs whose file ranges follow one another (at most a page
apart) with one more, a buffer list scattering them to their segments:
2 + 2 = 4 per spawn. A server that caps its replies (romfs replies with at most
its receive buffer) still takes one message per piece, now for the whole
image rather than per segment.

`spawn-storm` requires `loader.image_msgs_max` <= 4 (`SPAWN_IMAGE_MSGS_MAX`
in `tests/userland/vfs.c`): no spawn since boot, the boot servers included,
may take more.

```perf-evidence
claim: a spawn reads its executable and interpreter from the boot cpio with 4 messages instead of 10
metric: operation count: _IO_READ messages per spawned image (loader.image_msgs delta / loader.images delta, and loader.image_msgs_max)
command: CPUS=4 scripts/qemu-regress.sh --mode spawn-storm --keep-logs --timeout 600 (spawn_storm: loader line)
config: qemu-system-riscv64 8.2.2 virt, 4 vCPU, 256 MB, TCG, bundled OpenSBI, configs/defconfig; 1620 image loads in the storm, /bin/syscall_testing (790 KiB, 781 KiB of text) by default and the /bin/cat residents under --procs
baseline: 16200 messages for 1620 loads, 10.00 per spawn, loader.image_msgs_max 10 (one message per header and per PT_LOAD)
result: 6480 messages for 1620 loads, 4.00 per spawn, loader.image_msgs_max 4
rollback-threshold: any spawn from the boot cpio taking more than 4 messages (spawn-storm fails)
```

### Private file mapping

A private mapping of a file (`mmap(MAP_PRIVATE)`, which the loader's shared
text also is: `image_map_text` in `servers/roottask/sys/loader-elf.c`)
is resolved by roottask's `mem_map_fd` (`servers/roottask/mem/vm-fd.c`), which
sends `_IO_MMAP` to the server behind the file. To share one object among every
process that maps the same file, it used to follow with an `fstat` and a
mount-flags devctl: three messages per map, and a fourth, the close of the
server's new connection, when another object already holds the file (as every
spawn's shared text finds). A server that identifies the file in its `_IO_MMAP`
reply (`_IO_MMAP_REPLY_IDENT`, with mode, dev, ino, size, mtime and the mount
flags) saves the `fstat` and the devctl; the boot cpio and
romfs do. For a file already held, these servers also answer an identify-only
request without binding a new connection, so a duplicate private map costs one
message. The probe is chosen by server channel, before the file's identity is
known, so a cold file on an already-seen server costs an identification
request followed by a binding request. The request uses a formerly reserved
word for `_IO_MMAP_IDENT_ONLY`. A server that honors it sets both identity and
`_IO_MMAP_REPLY_IDENT_ONLY` in the reply and binds no connection; the explicit
reply bit distinguishes that case from a bound connection numbered zero. A
server that ignores the flag can still return a binding, which the mapper
closes if it identifies a duplicate. A server that omits identity keeps the
existing `fstat` and mount-flags fallback. A
server that leaves `_IO_MMAP_REPLY_IDENT` clear (the sticky-reload test server
in `tests/userland/sticky-reload.c`) keeps the old path; `lkl-fsd` has
no mmap handler. The `mmapfd.private_maps` and `mmapfd.private_map_msgs` keys of
`/sys/kstats` count them.

The following is the earlier identity-reply measurement; it predates the
identify-only request and its threshold is historical, superseded by the
duplicate-map threshold below.

```perf-evidence
claim: a private file mapping from the boot cpio or romfs costs 2 fewer messages: 1 instead of 3, or 2 instead of 4 with the duplicate connection's close
metric: operation count: messages to the file's server per private map (mmapfd.private_map_msgs delta / mmapfd.private_maps delta)
command: scripts/qemu-regress.sh --mode syscall-testing --keep-logs --timeout 900 (fdmem_private_map: lines)
config: qemu-system-riscv64 virt, 4 vCPU, 256 MB, TCG, bundled OpenSBI, configs/defconfig; a one-page PROT_READ MAP_PRIVATE map of /bin/true (cpio) and /usr/conf/passwd
baseline: 3 messages per map (4 with the close) with the servers not setting _IO_MMAP_REPLY_IDENT (_IO_MMAP, fstat, mount-flags devctl)
result: 1 message per map, 2 with the close, for both files
rollback-threshold: a private map of either file taking more than 2 messages (fdmem private map costs one message fails)
```

The identify-only request reduces the duplicate case by one more message. In
three fresh syscall-testing boots, both `/bin/true` and `/usr/conf/passwd`
reported one message for a private map while a mapping of the same file was
held. In one boot with the cpiofs and romfs identify-only handlers reverted,
both reported two messages and their tests failed. The synthetic server also checks a probe
miss, an identify-only hit, and servers that ignore the flag with and without an
identity reply. A miss on a different file at the same server costs two requests
rather than the earlier one; the fixture checks that count.

```perf-evidence
claim: a duplicate private file mapping from boot cpio or romfs costs one server message
metric: mmapfd.private_map_msgs delta per duplicate private map (one mmapfd.private_maps increment)
command: scripts/qemu-regress.sh --mode syscall-testing --timeout 900 --repeat 3 --keep-logs (fdmem_private_map: lines)
config: qemu-system-riscv64 virt, 1 vCPU, 256 MB, TCG, bundled OpenSBI, non-default .config with SMP and CONFIG_DEBUG_INJECT enabled; a one-page PROT_READ MAP_PRIVATE map while a mapping of the same file is held
baseline: 2 messages per duplicate map with cpiofs and romfs identify-only handlers reverted (_IO_MMAP and duplicate close)
result: 1 message for each map of /bin/true and /usr/conf/passwd in all three boots
rollback-threshold: either duplicate map sends other than one message or retains a connection
```

Those three boots and the reverted-handler control predate the mapping-index
change described below. On indexed builds based on pre-rebase revision
`f71ea11` (not part of the published history) with local
changes, one default-config and one instrumented syscall-testing boot each also reported `maps=1 msgs=1` for both
files. The focused indexed fixture below checks a duplicate mapping as well.

### Private mapping lookup work

`mem_map_fd` keeps an intrusive AVL index of shareable fd-backed objects under
`fdmem_mutex`. Its key orders server identity, file identity and mapping fd;
the server precheck and the exact file-identity lookup both descend this tree.
Objects stay indexed while on the zombie list and leave before their mapping
connection is closed. The index allocates no separate nodes, and a static
assertion keeps the enlarged fd object within `object_header.len`'s 255-byte
limit. The roottask vector has at most 65,534 slots (`ROOTTASK_VECTOR_MAX`); consequently
the index has at most that many nodes. A 32-comparison ceiling is the software
work budget for either search. For AVL height measured in nodes, the minimum
node count obeys `N(h) = 1 + N(h-1) + N(h-2)`, with `N(0)=0`, `N(1)=1`;
`N(23)=75024` exceeds the vector limit, so a valid tree is at most 22 nodes
high. The host invariant test samples balance during insertion and removal and
checks lookup steps against the more generous 32-step defensive gate with
65,534 nodes in ascending, descending and shuffled orders; the smaller churn
test checks every mutation. A separately constructed, minimum-size valid
height-22 tree has 46,367 nodes and exercises 22-node server and identity
misses as well as the lowest-fd identity lookup. The production searches are
bounded by the tree height argument above, rather than by the host full-key
lookup measurement. The host fixture imports the production vector limit and
fails its evidence assertion if that limit changes without review; its mutation
gate checks that a limit-only change is rejected for that reason.
This is a bound on tree operations, not a bound on total mmap latency, mutex
wait, descheduling, or the time of a comparison on a particular board.

The [fdmem occupancy contract](fdmem-occupancy-contract.md) defines the object
count, comparison domains and evidence needed to distinguish a measured peak
from an attained maximum.
The [mutex ownership evidence contract](fdmem-ownership-evidence.md) defines
the coverage and validity needed for complete ownership measurements.

For the current RV64 layout and the default 2 MiB roottask heap, each indexed fd
object, including a zombie, requests 240 bytes and occupies a 256-byte block
including its 8-byte header. The ordinary build asserts only that this object is
at most 255 bytes. `make check-fdmem-bound` additionally checks the built RV64
ELF's object/header sizes, arena size and large-allocation threshold, and runs a
bounded host allocator/roottask-heap spacing and size-class control using a
2 MiB host fixture regardless of target configuration. Object or
header size drift, an arena/configuration mismatch, or a large-allocation
threshold below the request plus header fails the evidence gate for review.
Other arena sizes are allowed but are outside the 2 MiB result below. The check
does not establish the allocation route, attained occupancy or full ownership
time. If the layout, allocation and
fixed-arena assumptions hold, the heap alone permits at most 8,192 such objects,
before vector storage or other allocations are counted. Since `N(18)=6764` and
`N(19)=10945`, the AVL argument above limits each tree search to 18 nodes. This is
a conservative, configuration-dependent analytical ceiling, not a measured or
attainable occupancy; changes to the object layout, allocator or heap size need
the calculation revisited. It does not bound mutex ownership time.

The instrumented QEMU fixture holds 256 distinct mappings on one server and
probes a cold second server, then frees all but one and probes again after the
cleaner drains the rest. It also checks duplicate-map messages and identity
changes. An earlier pre-index diagnostic reported dense and sparse vector
scans, but its log was not retained in the repository. A candidate log on
the test host has no recorded run identity. Earlier indexed runs visited 8 and 2
nodes, but their cold-binding drain wait accepted a nonzero count. They do not
establish the corrected fixture's sparse result; the corrected `fdmem-scan`
boot below uses the equality wait, shared comparator, and lowest-fd lookup.

The same fixture builds a separate synthetic 65,534-node index under a
test-process mutex. An earlier draft measured repeated misses and paired
`rdtime` reads, but its server probe followed only the right spine and predates
the shared comparator and lowest-fd lookup changes. The revised deepest-leaf
probe and its positive controls were rerun below. This synthetic tree, its
callbacks, heap layout and mutex are not the live roottask mapping cache.

The opt-in `make check-fdmem-scan-max` holds real mappings until a sampled
largest free heap extent reaches a reserve, checks the cold-server lookup, and
verifies cleanup. An earlier run reached 2,656 mappings, but the cold-binding
wait in that draft did not prove the server was cold after draining. A corrected
run is reported below. Its heap reserve is heuristic and leaves capacity unused;
it cannot establish maximum attainable occupancy. The elapsed
precheck measurement excludes mutex acquisition, other work within the lock,
metric updates and unlock, and includes preemption. Neither a sample nor a
synthetic tree establishes a hardware worst case; maximum-live-cache complete
`fdmem_mutex` hold time remains unmeasured.

After those fixture corrections, one instrumented QEMU virt boot with 256 MiB
RAM and one vCPU passed `fdmem-scan`: the 256-map live dense and one-map sparse
prechecks visited 8 and 2 nodes, taking 64 and 28 elapsed ticks respectively.
The separate synthetic 65,534-node tree visited 16 nodes for each deepest-leaf
server and identity miss. Across 512 repetitions, the cold-server first and
maximum times were both 450 ticks; the identity first and maximum times were
both 812 ticks. Paired timer and sink measurements ranged from 0 to 77 ticks.
The synthetic lookup uses an uncontended test-process mutex, not the
roottask mutex; repeated keys may be cache-warm and these samples include
preemption. The timebase was 10 MHz. The run identity recorded base commit
`f71ea11` and local changes; it did not capture the full build inputs.

A separate later instrumented `fdmem-scan` boot recorded boot-lifetime occupancy
peaks at object creation and zombie-list insertion. At the dense probe, with
256 distinct mappings held, the observed boot-wide object peak was 262 and the
zombie peak was 1. By the sparse probe, the observed boot-wide peaks were 262
and 207 respectively; they include activity from the rest of the boot. The 11 focused
checks passed. These independent peaks are workload observations, not a safe
maximum cache occupancy. The guest log was retained temporarily on the test
host, is not part of the repository, and may no longer be available. After the
run, selected source files were hashed. The recorded post-run `vm-fd.c` SHA-256 was
`ac18e1258b042eb9d135fd10be60284deeadf9d72e0cf8023ae603b6d8581cd2` and
`sticky-reload.c` SHA-256 was
`3ea4fc4ac6f60ec0fb4a3f82a151df40c259e30f713321521a5e06b4cb05e26b`.
These two hashes identify selected files after the run; they were not captured
from the build that booted and do not establish the complete build inputs.
`vm-fd.c` was formatted and its container helper was changed after those hashes
were recorded. A
kstats read can see a just-incremented gauge before
its peak update, and these samples do not establish complete mutex hold time.

A single corrected `fdmem-scan-max` boot with the default 2 MiB roottask heap
held 2,656 live mappings before its 1 MiB soft reserve was crossed, with the
sampled largest free extent dropping
from 1 MiB to 768 KiB over eight maps. Dense and drained sparse cold-server
prechecks visited 11 and 2 nodes in 44 and 15 elapsed ticks respectively; the
boot-wide precheck maximum was 3,948 ticks at 10 MHz. The corrected equality
wait confirmed cold-server bindings drained before the sparse probe. These are
single-run, reserve-limited observations, not the maximum live-cache hold time
or a hardware worst case. Its run identity recorded base commit `f71ea11` and
local changes, but not the full build inputs. The hard reserve was 512 KiB. After the roughly
one-second warm-up reset, this one-vCPU boot logged a cumulative kernel interrupt-off
maximum of 1,268,200 ns for class 8 (`LOCK_CLASS_CHANNEL`); the report does not
attribute it to the fill or the measured precheck; it is not a bound on the
roottask lookup.

The guest logs and run identities were retained temporarily on the test host,
not in the repository; they may no longer be available. The build inputs were
not fully recorded, so these observations cannot identify a complete build tree.

Two later QEMU experiments used a TCG memory-callback plugin to observe
`fdmem_mutex` owner intervals for one cold-server mapping in each fixture.
At 256 held maps, three observed uncontended intervals had a maximum of 1,441
ticks and totaled 1,867 ticks; at the reserve-limited 2,656-map fixture, three
intervals had a maximum of 1,687 ticks and totaled 2,144 ticks. Each observed
interval runs from an owner-word write from free to owned through the subsequent
owner-to-free write. Markers bracketed the mapping; the traces do not identify
which sub-operation each interval belongs to. The guest
reported a 10 MHz timebase, but these ticks represent instruction-count-driven
virtual time, not host or hardware elapsed time, and are not directly comparable
with the measurements above. Separate guest counters, sampled just outside
the markers, advanced by three segments and 1,528 or 1,805 ticks respectively.
Each counted segment starts after mutex acquisition and ends before its
statistics stores and unlock; matching counts do not prove one-to-one
attribution or complete callback capture.

Both experiments used disposable, test-modified builds on one vCPU with single-instruction
translation blocks, shift-7 icount and a non-inlined lock wrapper. GDB stopped
the guest for same-boot address checks and detached before the first measured
acquire; the plugin remained active during the observed intervals. The reserve
fixture stopped at its soft reserve, not a demonstrated maximum occupancy for an
unmodified build, and its
fill watchdog was increased from 120 to 600 guest seconds for this diagnostic.
Kernel, initramfs and tool hashes were recorded before and after each run, but
do not establish complete build inputs; no base commit was recorded in the
retained manifests. A strengthened post-run checker rechecked both original
captures successfully; its later hash differs from the original run manifest.
Guest, plugin, GDB and
checker logs are temporary artifacts on the test host, not part of this
repository. These observations cover only the marked uncontended paths. They do
not establish complete workload ownership, contended or SMP behavior, capture
of every memory access, or a hardware timing bound.

```perf-evidence
claim: server-key and file-identity AVL searches visit at most 32 nodes at the 65534-object vector limit
metric: nodes visited per index lookup
command: make -C tools/host host-tests; scripts/qemu-regress.sh --mode fdmem-scan --timeout 900 --keep-logs; scripts/qemu-regress.sh --mode fdmem-scan-max --timeout 900 --keep-logs
config: host invariant and mutation tests at 65534 nodes; QEMU virt 1 vCPU, 256 MB, TCG, CONFIG_INSTRUMENTATION=y, 10 MHz timebase
baseline: no pre-index measurement log was retained in the repository; a candidate temporary log has no recorded run identity; the source vector bound was 65534 slots, not a measured time
result: host diagnostic full-key lookups visited at most 19 nodes in measured insertion orders (the production searches are bounded by the AVL height proof); separate guest runs measured 8 and 2 nodes at 256-map dense and sparse prechecks, 11 at the reserve-limited 2656-map dense precheck, and 16 at synthetic deepest-leaf misses; guest logs are not in the repository and build inputs were not fully recorded
rollback-threshold: any host, synthetic or guest precheck lookup exceeds 32 nodes, or the held duplicate costs more than one server message
```

### Spawn TLB shootdowns

Every PTE change roottask makes to a spawn's address space while loading it
(the PT_LOAD and stack mappings, the `mprotect` that takes the text from
writable to executable) is a window that needs a TLB flush, and each used to
send the flush to every other online hart and wait for them
(`cpu_tlb_flush_complete`). The text `mprotect` also broadcast a `fence.i`,
and the loader's `msync(MS_INVALIDATE_ICACHE)` after it a second one. The
`tlb.load_*` and `icache.remote_syncs` keys of `/sys/kstats`
(docs/kstats.md) count them, and `spawn-storm` prints them after its storm.

While a process is being loaded the loader is its only thread, and a hart
that is not running in its address space holds no translation of it, since
`as_switch` flushes the whole TLB. So a change that frees no page (a MAP into
empty slots, a PROT) now flushes only the harts running in that address space,
usually none (a hart switching to it announces that in `pc_as_next`, fenced,
before it writes satp, so it cannot slip past), and the flush of every hart is
owed to the start
(`mm_load_settle`, from `kext_process_startup` and the exec image swap), which
pays it once together with the `fence.i` the text `mprotect`s owe. An UNMAP, a
MAP over a mapped page and a refused call still flush every hart at once. The
loader no longer sends the `msync`, and refuses the spawn when an `mprotect`
fails rather than starting it with writable text.

`spawn-storm` requires `tlb.load_over_half` not to rise over the storm: no
load may take more remote shootdowns than half its windows. It also requires
`tlb.load_full_flushes_max` to be at most 1, so no load since boot took more
than the one flush of every hart at its start. A load can need one more flush,
of a single hart: a hart that served the loader in the new address space leaves
it only on its way back to user mode (`kernel_exit`), and one that its host
stalls there is still in it at the loader's next PTE change. One CI storm had
1821 shootdowns for 1820 loads. A test kernel that held one in 16 of those exits
for 1 ms had the same count in three of six storms. So the storm may cost one
shootdown more for every 20 loads, and none on one hart. Its `tlb.load_icache`
must rise by exactly its loads (none on one hart): each storm load writes no text,
since its images are in memory before the storm, and maps text, so it owes the
one `fence.i` broadcast at its start, and the total matches only if every load
paid exactly that one. The kernel counts both per load (`mm_load_settle` in
`kernel/ext/manipulate.c`), so neither bound needs a margin for the rest of the
system. Of the 4.00 `icache.remote_syncs` per load the storm measures, that one
is the load's; the other 3 come from the child's own run after its start, its
dynamic linker's `mprotect`s, and are printed but not bounded. A cold load,
which writes an image's text for the first time, fences once per run of text
pages it writes and is not bounded: `tlb.load_icache_max` reached 9 for the
first process of the boot and 5 for two later first loads of an image.

```perf-evidence
claim: a spawn sends one remote TLB shootdown instead of one per page-table window, and its fence.i broadcasts drop from one per text segment and msync to one per load
metric: operation count: tlb.load_shootdowns and tlb.load_windows deltas per tlb.load_starts delta, tlb.load_shootdowns_max (the most of any kind one load took, since replaced by tlb.load_full_flushes_max), tlb.load_over_half; icache.remote_syncs delta per load (the whole system's, so it includes the child's own run, its dynamic linker's mprotect of libc.so among it)
command: CPUS=4 scripts/qemu-regress.sh --mode spawn-storm --keep-logs --timeout 600 (spawn_storm: tlb line)
config: qemu-system-riscv64 8.2.2 virt, 4 vCPU, 256 MB, TCG, bundled OpenSBI, configs/defconfig; 1620 loads in the storm
baseline: 32414 windows and 32414 remote shootdowns for 1620 loads, 20.00 of each per load, tlb.load_shootdowns_max 21; icache.remote_syncs 9.00 per load
result: 32414 windows and 1620 remote shootdowns, 20.00 windows and 1.00 shootdown per load, tlb.load_shootdowns_max 1, tlb.load_over_half 0; icache.remote_syncs 4.00 per load, of which tlb.load_icache 1.00 (1620 for the 1620 loads; the other 3 are the children's own dynamic linkers after their start)
rollback-threshold: any load with more remote shootdowns than half its windows, tlb.load_full_flushes_max above 1, a storm with more remote shootdowns than 1.05 per load (any at all on one hart), or a storm whose tlb.load_icache delta differs from its tlb.load_starts delta (spawn-storm fails)
```

The same counts on hardware (FU740) are not measured yet, nor the time a
spawn saves there; both are open.

### TLB shootdown waits

A remote shootdown costs its sender two waits: the interrupts-off `as_slock`
span of the page-table call before it, timed as `RTMUX_TCTL_PTE_SPAN` times it
(from before the lock, so the spin for the lock is included, to just before the
unlock), and, with the lock dropped, the wait from the end of its first round
of IPIs to the last acknowledgement, the IPIs re-sent every 1024 spins included.
The wait is elapsed time as the sender sees it: its own interrupts taken in
the wait, and any time its vCPU spends descheduled, count, so a figure bounds
the targets' answer from above and does not attribute the delay to them.
An instrumented kernel keeps the longest of each per sending hart
(`RTMUX_TCTL_SHOOTDOWN_SPAN`), and `rt-check-instr` prints them since boot from
`/bin/pte-span` as `tlb-shootdown:` lines, one per hart; the mode fails without
them. The span is counted only for calls through `ksys_manipulate` that sent a
remote shootdown; the wait for every remote shootdown, page-table call or not.

Five four-hart runs of `rt-check-instr` (QEMU 8.2.2 virt, TCG, 1280 MiB) on a
64-core host loaded by other QEMU guests and builds (load average about 50).
Run 1 ran `CPUS=4 RTMUX_TIMEOUT_SCALE=3 scripts/qemu-regress.sh --mode
rt-check-instr --keep-logs`, without `--timeout`: it ran out of its 540 s in
mem-pressure after the figures were printed. Runs 2 to 5 ran with `--timeout
900` added. Runs 2 and 3
each failed one latency probe unrelated to shootdowns (teardown-span's gate
revoke ratio, then ipc-roundtrip's iov steps), which pass and fail from run to
run on that host; runs 4 and 5 passed. Runs 1 to 4 sampled the span's end a few
instructions later, after the range probe's note; run 5 samples it where
`RTMUX_TCTL_PTE_SPAN` does.

| Run | Hart | Shootdowns | Longest `as_slock` span | Longest acknowledgement wait |
| --- | --- | --- | --- | --- |
| 1 | 0 | 433 | 25.8 us | 6.06 ms |
| 1 | 1 | 422 | 31.6 us | 38.90 ms |
| 1 | 2 | 195 | 36.8 us | 12.44 ms |
| 1 | 3 | 160 | 49.2 us | 10.06 ms |
| 2 | 0 | 469 | 22.4 us | 1.95 ms |
| 2 | 1 | 364 | 24.7 us | 5.34 ms |
| 2 | 2 | 175 | 24.2 us | 2.11 ms |
| 2 | 3 | 197 | 33.1 us | 2.10 ms |
| 3 | 0 | 461 | 36.9 us | 3.07 ms |
| 3 | 1 | 406 | 110.0 us | 3.74 ms |
| 3 | 2 | 144 | 56.2 us | 42.12 ms |
| 3 | 3 | 197 | 25.9 us | 1.07 ms |
| 4 | 0 | 467 | 12.4 us | 2.59 ms |
| 4 | 1 | 381 | 32.2 us | 1.03 ms |
| 4 | 2 | 163 | 16.4 us | 2.54 ms |
| 4 | 3 | 210 | 68.2 us | 0.16 ms |
| 5 | 0 | 421 | 19.9 us | 1.70 ms |
| 5 | 1 | 406 | 32.3 us | 2.05 ms |
| 5 | 2 | 190 | 22.1 us | 3.12 ms |
| 5 | 3 | 207 | 39.8 us | 1.54 ms |

The span stays within about a tenth of a millisecond. The acknowledgement wait
is, on a loaded TCG host, mostly a matter of whether the targets' vCPU threads
run, though the sender's own can count too: the first run's longest
interrupts-off spans were 6.9 to 14.1 ms per hart. The 38.9 and 42.1 ms waits
are why a late hart is reported at 250 ms rather than the 10 ms first proposed
(docs/smp-contract.md, IPI Commands). These are loaded-host TCG figures from
five boots and no budget is asserted on them; a board's figures are open.

### Image text per process

Every process running `/bin/syscall_testing` runs three images: the
executable (198 pages of text and read-only data), the dynamic linker
`/lib/ld.so.1` (29) and `libc.so` (62), 292 read-only PT_LOAD pages listed
counting the pages two segments share once per segment. `test_shared_text`
(`tests/userland/shared-text.c`, run by the leak gate after killspawn) keeps
8 children of the same binary alive together, has each report the physical
page behind every one of its read-only PT_LOAD pages (`mem_offset`), and counts
the pages the parent, running the same images, does not have: the text each
child adds. It also reads one child's resident pages from `/proc/<pid>`
(`DEVCTL_PROC_PAGEDATA`): all of them, and the private ones (anonymous
mappings, which no other process maps), and the drop in `pa.free_bytes` per
child.

The loader used to copy the executable's and the dynamic linker's text into
anonymous pages of each process. The dynamic linker mapped `libc.so` from the
file, but every mapping of a boot cpio file got a cpio connection of its own,
and with it a mapped-file object of its own (`servers/roottask/mem/vm-fd.c`),
so no page of it was shared either; on top of that, `as_mmap` reserved an
anonymous copy of every private file mapping for copy-on-write, a second 62
pages per process for `libc.so`.

Now the loader maps every read-only PT_LOAD the file covers whole from the
file, privately (`image_map_text` in `servers/roottask/sys/loader-elf.c`). A
private mapping of a file on a read-only file system finds the object that
already holds the file, by server channel, device, inode, size and
modification time, and closes any duplicate connection the server made for it
(`vm_fd_find`); a read-only private mapping reserves no copy, which
`privatize()` allocates if an `mprotect` makes the mapping writable. That
`mprotect` used to set the write bit on the shared pages; it now gives the
process its own copy first (`as_mprotect`), which the gate checks for the
executable's text and for `libc.so`'s. While the process is loading, the
kernel owes the fence.i of an executable map to the start (`mm_load_settle`),
as it does for the text `mprotect` the copied segments needed, so a spawn
still broadcasts 4 fence.i on average (`spawn-storm`, 4 vCPU). Mapping the
text from the file leaves a spawn's TLB windows where they were: the storm
still counts 32414 windows and 1620 remote shootdowns for 1620 loads, 20.00
windows and one shootdown per load, as in the block above.

A program run from the `/usr` romfs (the NVMe disk image) shares its text the
same way: romfs answers roottask's `_IO_MMAP` by binding an OCB for the file to
roottask's mapping connection (`fs_mmap` in `userland/romfs/main.c`, as
`cpiofs_mmap` does), at most half of its 64 OCBs, so mappings never take the
ones opens need. Without it every read-only segment of a romfs image paid a
connect, an `_IO_MMAP` that failed ENOSYS and a disconnect, and was then copied.
`test_shared_text_disk` (`tests/userland/shared-text.c`, in the exec suite)
spawns two children of `/usr/bin/syscall_testing` in `syscall-testing-disk`
and requires the second to add fewer than 10% of its text pages over the first:
it measured 0 of 304, against 213 without `fs_mmap` (the executable's text; the
dynamic linker and `libc.so` come from the boot cpio). Other modes have no copy on
`/usr` and skip it.

The leak gate requires that the 8 children add fewer than 10% of their
8 x their text pages, and that one child hold at most 247 private pages beyond
its executable's writable segments (`ST_PRIVATE_OVER_IMAGE_MAX`). A bound on
the child's whole private count (668 when first measured, 898 with the text
copied) moved with the test binary's own data and bss: adding the rt-abuse
sources grew its bss by 275 pages and its private count to 943, while the
count beyond the writable segments stayed at 247 on both builds (668 - 421 and
943 - 696 pages).

`libc.so` is linked with `-z separate-loadable-segments`, which starts its
writable data and bss on a page boundary (`lib/libc/Makefile`). Packed, they
started at the offset the preceding sections left in the file, and 19.9 KiB of
them spanned five or six pages according to that offset: a build whose text and
read-only data had grown, with the data and bss 8 bytes larger, held 248
private pages beyond its executable's writable segments instead of 247 or
fewer, and failed the gate.

```perf-evidence
claim: the read-only pages of a process's images are shared with every other process running them instead of copied into each
metric: memory: text pages a child adds (its read-only PT_LOAD pages whose physical page the parent running the same images lacks, of 8 children x 292), private resident pages of one child (DEVCTL_PROC_PAGEDATA, anonymous mappings), pa.free_bytes drop per child
command: scripts/qemu-regress.sh --mode leak-gate --laps 1 --keep-logs (shared_text: line)
config: qemu-system-riscv64 8.2.2 virt, 1 vCPU, 256 MB, TCG, bundled OpenSBI, configs/defconfig; 8 children of /bin/syscall_testing --shared-text-child alive together
baseline: 2336 of 2336 text pages added (100.0%), 292 per child; one child 960 resident pages, 898 private; pa.free_bytes 4211712 bytes (1028 pages) per child (two runs: 4213248 and 4211712)
result: 0 of 2336 text pages added (0.0%); one child 960 resident pages, 668 private; pa.free_bytes 2762752 bytes (674 pages) per child (two runs, both the same)
rollback-threshold: 10% of 8 x the text pages added, or more than 247 private pages in one child beyond its executable's writable PT_LOAD pages (leak-gate fails); measured 247 with 421 writable pages (668 private) and with 696 (943 private, text_pages=297, 0 of 2376 added)
```

### Spawn and untouched bss

`icount-gate` spawns two fixtures with `posix_spawn` and waits for each with
`waitpid`, sixteen times to warm up and then forty times under the counter:
`/bin/spawn-bss-0` and `/bin/spawn-bss-8m`, built from one source
(`tests/userland/rt-latency/spawn-bss.c`) that differ only in 8 MiB of bss the
program never touches. Their writable PT_LOAD has the same `p_filesz` (0x170)
and a `p_memsz` of 0x178 and 0x800178. The bracket runs from the call to
`posix_spawn` to the return of `waitpid`: the load by roottask, the child's
dynamic linker and run to `exit`, and the part of the child's teardown that
roottask does before it answers the wait. Roottask's cleanup
(`proc_terminate_pid`, `servers/roottask/proc/exit.c`) destroys the child's
event registrations, channels, timers, fd and channel connections, sysconf and
hardware resources, then unmaps the whole address space (`munmap` over all of
it and `as_mdestroy_pid`, which give the pages back to the allocator), shuts
the process down, detaches its root and cwd and its sticky names, and only then
answers a waiter queued by the parent. When the parent's wait is queued before
the child exits, the unmap is therefore inside the bracket; a `waitpid` that
roottask handles while that cleanup runs can be answered before the unmap, since
the exit status is visible from its start. The probe does not check which of the
two a sample was. The final reap (`proc_terminate_reap`, which destroys
the process) runs after the waiter is answered, so the parent can hold the
status before the reap is done: that work falls inside the bracket only when
roottask finishes it before the woken parent runs again, and otherwise is
counted in a later sample's bracket or in none.

The loader maps each writable PT_LOAD `MAP_PRIVATE | MAP_ANON | MAP_ELF |
MAP_FIXED` over its whole `p_memsz` (`elf_load`,
`servers/roottask/sys/loader-elf.c`), and the anonymous path backs every page
at map time: `as_mmap_map` (`servers/roottask/mem/as/mmap.c`) adds the
physical memory for the whole range and sets `preload` to the mapping's size
("No demand paging: all pages are allocated upfront"), and `setup_mappings`
zeroes each page that is not already marked zeroed with `kernel_page_zero`
(`pq_init_run`, `servers/roottask/mem/mm-reference.c`) before it enters the
page table. RTMux has no anonymous fault path to defer that to: a user page
fault on an unmapped page is a signal (`arch/riscv/trap-handler.c`), not a
request to roottask.

| Row | Lowest | Samples at the lowest | Median (rounded down) |
| --- | --- | --- | --- |
| `spawn-bss-0` | 2703763 | 1 of 40 | 2707084 |
| `spawn-bss-8m` | 4828109 | 1 of 40 | 4828170 |

The 8 MiB cost 2121086 instructions at the median (2124346 at the lowest),
78.4 percent of `spawn-bss-0`. Spread over the 2048 pages that is about 1040
instructions a page, an end-to-end difference between the two spawns, not the
cost of one step: it holds the allocation, the zeroing and the page-table
entries at load, and, in the samples whose wait was queued first, the unmap and
the freeing of the same pages at exit, and these rows do not split it between
them. The median is the mean of the two
middle samples, rounded down to a whole instruction (the probe divides the sum
by two in integers). Before
roottask cleared a page 64 bytes a pass, the same 8 MiB cost 4002664 at the
median (6501481 and 10504145). Before the lookups on the boot image went through
an index, `spawn-bss-0` read 6282032 at the median and `spawn-bss-8m` 8438175.
The rows are not gated: a sample's count moves by up to about 50000
instructions, as roottask's allocators and the process table move from one
spawn to the next, so only one or two of the forty samples give the lowest and
the gate's rule of ten is not met. Each is printed as an `info` line with its
lowest, the samples at it and its median, and a spawn or wait that fails fails
the probe.

## Instruction-Count Gate

Wall-clock rows above depend on the host, so no wall-clock row blocks a change.
A row that counts the instructions a named kernel path retires does not: on one
hart under QEMU's instruction-count clock (`EMU_ICOUNT=1`) the same path
retires the same instructions on every run. `make check-icount-gate` boots
`tests/userland/rt-latency/icount-gate` in that configuration and fails when a
count moves.

The boot line carries `rtmux.icount=<shift>`, and only then does the kernel let
user mode read `instret` (`arch/riscv/startup/init-cpu.c`); an ordinary boot
keeps that counter trapped. Only the boot hart is set up, so the mode is a
one-hart mode.

Calibration runs before any row, and the run is rejected when any step fails:

- the boot line asks for the instruction-count clock, and `CPUS` is 1
  (`scripts/qemu-regress.sh` refuses any other setting, and the guest checks
  its own hart count and boot line again);
- an empty bracket (two reads of the counter) costs the same on ten samples;
- a loop of known length costs exactly its length, 1 + 2n instructions at
  n = 100 and n = 10000, so the counter is exact and the bracket adds nothing
  that depends on the loop;
- a loop of one million instructions advances the time counter by the amount
  the clock shift predicts, within 5 percent, so a mismatched shift or clock is
  caught;
- a null kernel call retires kernel instructions, so the counter covers both
  user and supervisor mode.

Privilege coverage: user and supervisor mode are counted and checked. Firmware
(machine mode) is not checked, because user mode has no call that reaches it
alone; a path that enters firmware is not a gated row. Measured with shift 1:
the empty bracket costs 1 instruction (2 counter units on QEMU 8.2.2), and a
one-million-instruction loop
advances the time counter 40129 ticks (2006486 instructions including timer
interrupts).

Each row is measured up to forty times. Every sample starts from a fresh clock
reading (not a tick boundary: the clock has nanosecond resolution), and the
sample is the counter difference minus the empty bracket. A row is gated when at
least ten samples give its lowest count. A timer interrupt that lands inside a
bracket only adds instructions, so a disturbed sample is higher and is
discarded; extra work on the path raises the lowest count itself and fails the
baseline. The lowest count is the warm path: work that runs in only some
samples, with warm-up and state otherwise the same, is not seen, and a row that
needs that is not gated here. A row with fewer than ten agreeing samples fails
the run and prints all forty. The counter reads instructions on QEMU 11.0 and 2^shift times that
on QEMU 8.2.2 (the empty bracket costs 1 or 2 at shift 1); calibration finds
which, accepts only those, and every count is in instructions, the same on both.
A row whose `target` names 11.0.0 was recorded there, and CI checks it on
8.2.2.
The rows below are the segments gated so far:

- null kernel call: the `ecall` of slot 0 through trap entry, dispatch and
  return;
- same-priority yield round trip: one `sched_yield` of a FIFO thread with a
  peer of equal priority that yields straight back, so two context switches
  and the peer's own call and loop step;
- direct message round trip: `msg_send` to a higher-priority thread of the same
  process, which receives and replies, so one send, one receive and one reply.
- priority-donating and notification round trips: the same send with a server below
  the client, and a notification sent and taken off again. The message round
  trips rose by 13 and by 54 when a wakeup came to read the priority it goes by
  only after it has made the thread READY or RUNNING, behind a full fence, and a
  priority change of a waiting thread to look again behind one
  (`ready_queue_prio`, `reprio_missed_wake`), by a further 3 each when kernel
  exit's test for special-return work left its straight line (the exit that
  follows a reschedule now jumps to it and back), and by a further 10 and 5 when
  each wake came to look whether a settle of the thread's priority is still
  queued and mark it to settle itself before it resumes (`thread_note_wakeup`,
  `RTMUX_ATF_PRIO_SETTLE`), by a further 3 and 4 when each checkpoint of a
  detach came to test for a reschedule posted on the thread as well
  (`RESCHED_POSTED`), and by a further 25 and 23 when each send came to leave
  its coid on the thread for a detach's wakes to mark, then take it back with an
  exchange and test it, and its hand-off to fence before it publishes the wait
  (`send_coid`, `send_detach_recheck`);
- semaphore round trip: `sem_post` to a same-priority peer and `sem_wait` for its
  post, so a sync wait on a chain, a wake and two context switches. Sync chains
  are keyed by physical address, so a semaphore that shares its chain with an
  unrelated waiter pays a longer walk depending on page placement alone; the row
  measures four adjacent semaphore pairs and keeps the lowest settled count.
  The walk past an unrelated waiter on a shared chain is the shared-chain
  row's, below.
  The row rose by 14 when the wake came to read the priority it queues the
  thread at only after it has made the thread READY, behind a full fence, so
  that a priority change racing the wake is never lost (`ready_queue_prio`),
  and by a further 10 when the wake came to look for a queued settle of the
  thread's priority (`thread_note_wakeup`);
- timed wait satisfied early (`timed-wait-early-1`, `timed-wait-early-256`):
  the semaphore round trip with a `sem_timedwait` deadline 2 ms out, taken per
  sample, that the peer's post beats, so the wait arms the earliest timer and
  its wake cancels it, and the kernel finds the next deadline
  (`timer_recompute_deadline`) with one and with 256 far-future timers armed
  at one deadline (the first period boundary at least an hour ahead, plus half
  a slot: the middle of the monotonic queue's first slot). Each sample starts
  at one place in the wheel's period (`wheel_sync` on CLOCK_REALTIME, the
  semaphore timeout's clock), so its 2 ms deadline lands in the middle of the
  time-of-day queue's first slot on every boot, where both rows read 9300;
  before that the place followed the boot time, and the rows read 9291 or 9297
  as the image moved it. The two must be equal, and the probe fails when they
  are not: the recompute stops in each slot at its first entry that is not
  CLOCK_SOFTTIME, as each slot is sorted and the TOD conversion keeps the
  order. Before that it walked every armed timer with interrupts off, and the
  rows were 9319 and 12124, about 11 instructions per timer; the walk of the
  slot an insert lands in, which still grows with the timers that hash there,
  is not in these rows, nor is a slot's run of leading CLOCK_SOFTTIME entries,
  which the recompute still walks. Both gated rows fell from 9300 to 9299
  when `sem_timedwait` came to read the arm's result through
  `__libc_timeout_arm`, and rose to 9307 when it came to saturate its deadline
  (a negative check and two bound compares) rather than wrap a far one, and
  fell to 9287 when the kernel came to read the semaphore through
  `sync-word.h`, whose inline accesses replaced a call, and to 9280 with no
  change to the kernel when roottask came to keep a static reserve for listing
  a parent's children (the timer-disarm-earliest rows moved with it, 909 to 902
  and 921 to 920), and all six moved back when roottask's log ring went from
  1 MiB to 128 KiB (both timed-wait rows to 9287, timer-disarm-earliest to 909
  with 1 other timer and to 921 with more): where the system's own timers
  fall still moves these rows (a 1 ms wait added at roottask's start gives the
  9287 set with the larger ring and the 9280 set with the smaller one).
  The timed-wait rows fell to 9281 when libc's calls to its own functions came
  to be bound at link time, which saves the three instructions of a PLT entry
  per call, and to 9274 with the timer-disarm-earliest rows (902 and 920), again
  by where the system's own timers fall, when the kernel's memory copy came to
  move whole words. All six moved back, to 9281, 909 and 921, when roottask
  came to keep its process slots in chunks;
- channel create and destroy: one object created and freed. Its allocation comes
  from the freelist, so it does not reach the surplus heap return that
  `object_free` makes after dropping `soul_slock`; that branch is not gated.
- message queue send and receive: one non-blocking `mq_send` and `mq_receive` of
  8 bytes on an empty queue, through the descriptor's own mapping and the
  queue's uncontended process-shared mutex, with no server call. It was
  132126 instructions when each call mapped the queue for itself (`fstat`,
  `mmap` and `munmap` to the shm server, and the page-table work); keeping the
  mapping from `mq_open` to `mq_close` brought it to 985, and binding libc's
  calls to its own functions at link time to 889.
- connection lifecycle: a channel created, one connection attached and detached, the
  channel destroyed, one sample each. Its count above the channel row is the
  connection's share. It rose by 11 when each checkpoint of the detach came to
  test for a reschedule posted on the thread as well (`RESCHED_POSTED`), and by
  a further 25 when the detach's wakes came to read each thread's send mark,
  fence, and read its wake count before its state (`send_coid`,
  `force_ready_wait`). It fell from 10857 to 7487 when a capability scan came to
  stop at the highest slot the table ever filled (`scan_end`), as the detach and
  the destroy of the channel look for capabilities to revoke;
- connection reuse: one connection attached and detached on a channel kept across the
  samples. A last client detach from a channel made without the disconnect notice used
  to leave the server's side of the connection published until the channel was
  destroyed, so a loop of attach and detach added a slot and a longer scan every time
  (the count rose by 12 per cycle, and the attach failed after 8400 to 12900 cycles);
  the next attach to the server now reaps it and defers the free past a grace period,
  so this row repeats and includes the reap but not that grace period, which an attach
  in four waits for (the gate keeps the lowest samples). It rose by 17 when each
  checkpoint of the detach came to test for a reschedule posted on the thread as
  well (`RESCHED_POSTED`), and by a further 25 when the detach's wakes came to
  read each thread's send mark, fence, and read its wake count before its state
  (`send_coid`, `force_ready_wait`). It fell from 4401 to 3560 with the shorter
  capability scan, though this connection has no capability to find.
- connection with a capability: the reuse row with a `connect_server_info` between
  the attach and the detach, which mints the connection's capability, so the detach
  has one to revoke, as the close of a file has. It read 7471 when the detach read
  all 128 slots of the table to find the capability and again to retire its group,
  and 5074 with both scans stopping at the highest slot the table ever filled.
- thread create and join: `pthread_create` with default attributes and
  `pthread_join`, so the create, the new thread's first run and return, its
  exit and reap (`thread_destroy`, with its grace period, which finds no other
  hart to wait for) and the join's wake. The thread runs at the probe's
  priority, so it first runs when the join blocks. The stack comes from
  roottask's cache once the warm-up has filled it; a create that has to map a
  new stack is not this row's.
  The row fell from 36112 to 32577 when the reap stopped walking every
  process's capability table for caps naming the thread while no THREAD cap
  has been made (`rtmux_cap_type_minted`): that walk visited each process slot,
  so its share grew with the number of processes (about 4600 instructions a
  reap with 13 slots, about 68000 with 73). It rose by 56 when a kept stack's
  map entries came to carry a mark, set when the exit keeps the stack and
  cleared when the next create takes it (`EXTRA_FLAG_STACK_KEPT`).
  It fell by 16 when the allocator's lock came to be taken through the mutex
  fast path and kernel wait directly, without the `pthread_mutex_lock`
  wrapper (`__libc_untracked_lock`), as the create allocates. It rose by 15
  when `pthread_exit` came to tell the signal code it is leaving, before its
  cleanups and after its destructors (two calls that return at once when no
  signal mask scope is open and no thread is leaving). It rose by
  31, to 31673, when roottask came to keep its process slots in chunks, as each
  lookup of a slot now loads the address of its chunk first. It fell by 12,
  from 31580 to 31568, when `pthread_exit` came to run thread-specific data
  destructors in a function of their own, called only for a thread that has
  stored a value: the probe's thread never has, and its exit no longer saves
  and restores the registers of the destructor loop.
  Each sample allocates three kernel objects, the thread and its timeout timer
  among them, and frees them again. A freed object stays in its type's pool
  unless the pool holds more than the most in use over the type's last 100
  allocations, and goes back to the kernel heap otherwise; an empty pool grows
  from the heap. The row's 56 samples need not span such a window, and the
  timed-wait rows before it leave 256 spare timers, so a sample could grow
  from the heap and free back to it, and its count then held two walks of the
  heap's first-fit free list, whose length the whole boot sets: with the probe
  of the change that added the rows after it, under OpenSBI 1.7, the walks
  took 136 instructions more than with main's probe (32753 against 32617, each
  the same in 20 boots), with no change to the path. Before the row, outside
  its bracket, the probe now makes and destroys 2560 timers one at a time,
  which brings the timer pool down to its floor, then makes and joins 128
  threads, which span a whole window: every sample then takes its objects from
  the pools and returns them there, with no heap call, and the row fell by
  1108, to the same count with either probe and either firmware. It rose by 137
  when each create came to reserve the notification of the thread's unblock,
  given back at its reap (`object_reserve`, `RTMUX_ITF_UNBLOCK_RESERVED`): a
  destroy, signal or timeout that ends a reply wait can then always tell the
  server.
- contended mutex round trip: two same-priority threads and a mutex handed from
  one to the other, so each sample is a `pthread_mutex_unlock` that wakes the
  waiter and a `pthread_mutex_lock` that blocks, then the peer's unlock and its
  own blocked lock; a blocked wait and a wake in each direction, and two context
  switches. The uncontended fast path never enters the kernel and is not this
  row's. It rose by 22 when each blocking lock came to test whether it may wait
  at all (a trylock fails without queueing), and by 6 more when it came to test
  whether its mutex timeout had already passed (an expired deadline fails
  without queueing), with its kernel call ending in a tail call shared with the
  trylock (`mutex_lock_call`).
- stepped message transfer: the direct round trip with a 256 KiB send, which
  the kernel copies in steps (`xfermsg_bounded`, `xfer_piece_done`): a step
  ends when another thread wants the hart or when the entry's 100 us budget is
  used, and the call restarts from the saved cursor. The budget runs from the
  end of the entry's first piece and is checked only at the next clock read, so
  an entry works up to two pieces plus 100 us. The steps are set by the
  instruction-count clock, so they fall in the same places every run, and a
  count that includes one is the cost of the whole copy, the restarts and the
  budget checks, about 0.7 instruction a byte. A transfer that fits one piece
  (the sized rows) never reads the clock and is not this row's.
- reply claim: the direct round trip with a 256 byte send of which the server
  receives the first 8 bytes, then reads the rest with `msg_read` and writes
  the reply with `msg_write` before it replies, so each of the two takes the
  claim on the reply-blocked client (`reply_client_claim`, `MSG_DELIVERY`) and
  gives it up (`msg_claim_release`). The claim is taken in every configuration
  and on one hart is uncontended, so it is a fixed path; the retry when another
  hart holds the claim (`EAGAIN`, the call restarted) needs a second hart and
  is not gated.
- message size sweep: the direct round trip with a send of 64, 1024 and 4096
  bytes. A send of at most 256 bytes is copied into the sender's short message
  buffer; a longer one goes through the bounded transfer, inside one piece, so
  the 64 byte row takes the short path and the other two the transfer path, and
  the 8 byte round trip is the floor. From 64 to 1024 bytes the difference is
  about 1.5 instructions a byte and includes that change of path; from 1024 to
  4096 bytes, both on the transfer path, it is about 0.6 a byte of copying. A
  change to the per-byte cost shows in the difference between two rows as well
  as in each. The server's loop is inside every bracket, so a change to the
  probe's own server moves the message rows together. Each of these rows, the
  donated round trip, the stepped transfer and the reply claim among them, rose
  by 1 when libc's reply and error calls came to pass a flags argument the
  kernel reads: 0 from the ordinary calls, `RTMUX_REPLY_OWN` from the own-only
  ones. In the same change `signal-self` rose by 2, `pte-map-256k` by 4,
  `pte-unmap-256k` by 6 and `process-switch-roundtrip` by 1: roottask's answers
  take that call, `msg_info`, which roottask asks for each map and unmap, and
  the reply's check came to tell a record released by another thread's answer
  from a stale one, and roottask's memory server came to refuse a map request
  whose rcvid `msg_info` marks stale (`RTMUX_MI_STALE`) before doing its work.

- first FP instruction (`fpu-first-use`): a thread created and joined for
  each sample, outside the bracket, which is the new thread's own: its first
  `fadd.d` traps with FP off (`fpu_first_use`, `arch/riscv/trap-handler.c`),
  which loads the save area `thread_create` allocated zeroed, takes the hart's
  registers and retries the instruction. A thread made at boot, whose save area
  is allocated by its first use, is not this row's. The probe fails a count
  under 20, which would mean the instruction did not trap. With FP off the
  instruction is illegal, and the trap goes first to OpenSBI in M-mode, which
  tries to emulate it and sends it on to the kernel: 366 of the 633
  instructions are OpenSBI's, so the count is keyed to the firmware
  `scripts/emu.sh` boots, the distro OpenSBI 1.7 for the distro QEMU; QEMU's
  bundled OpenSBI 1.3 reads 576.
- signal to itself (`signal-self`): `kill()` of the caller's own pid is taken
  in libc and never enters the kernel, so the row sends the `_PROC_KILL`
  message `kill()` sends for another pid. The row ends at roottask's reply:
  the request, roottask's check of the sender, and `kext_signal_deliver`, a
  notification on the probe's system channel that makes its system thread
  ready. Roottask replies with success also when the delivery failed, so the
  wait for the handler, outside the bracket, is bounded by a watchdog thread
  armed before the row's first sample, which ends the wait and fails the row.
  That wait, the system thread's return from its receive through `specialret`
  (which copies the notification out), libc's dispatch, the handler and the
  probe's wake, is not gated: one wait in every eight reads about 2150
  instructions fewer, before the handler is entered, than the rest (4498
  against 6648), also with each wait started right after a clock interrupt,
  and the period became seven when the watchdog thread was added, so neither
  one wait nor a fixed sum of them settles. The cause is not found; it is not
  `object_free`'s return of a soul to the heap, as no-ops added there moved
  neither count. The probe prints the waits' counts, after the warmup, as an
  info line (`info signal handler wait, not gated, samples:`), so the cost of
  `specialret`, the handler's dispatch and the wake stays visible.
  The row fell by 3, from 19644 to 19641, when libc's own calls came to be
  bound at link time, and rose by 17, from 19641 to 19658, when roottask
  began to keep a signal the channel has no room for: `signal_post_locked` now
  looks at the target's kept set before it asks the kernel, and
  `kext_signal_deliver` checks whether the notification was queued.
  It rose by 2 when roottask's walks of its process slots came
  to end at the highest slot used: the walk for a group is in the function that
  also serves one pid, which now saves one more register. It rose by 9
  more when roottask came to keep those slots in chunks.
- semaphore round trip on a shared chain (`sync-roundtrip-shared-chain`): the
  semaphore round trip with a third thread waiting on a semaphore 2048 bytes
  away in the same page. The chain index takes key bits 4 to 10 exclusive-or'd
  with bits 13 to 19 (`sync_chain_idx`), so the two share a chain wherever the
  page lands. Inside the bracket the probe's post of the first semaphore
  searches past the other waiter for the peer, and the peer, once it has posted
  back, waits on that semaphore again on the same chain before the probe runs:
  14 instructions above the round trip on a chain of its own
  (5419), and the probe fails the row when it is not above. It runs at four
  places in the page and keeps the lowest settled count, as the round trip row
  does.
- anonymous map and unmap of 256 KiB (`pte-map-256k`, `pte-unmap-256k`): one
  whole `mmap` of 256 KiB of anonymous memory at a hint, and one whole
  `munmap` of it, inside one 2 MiB region: roottask's work, its page-table
  calls and the kernel's, as the caller sees them, not the `as_slock` hold
  alone. Every page is backed at the `mmap`, as there is no demand paging, so
  the rows make no `mlock`, which libc answers without a kernel call. The map
  takes about 0.27 ms of the instruction clock, a quarter of the 1 ms clock
  period, so most of its samples take no clock interrupt (one in five reads
  347 above the rest); at 1 MiB the map took 1.07 ms and every sample
  held an interrupt, so its lowest count was not the path alone. It fell by
  58025 when roottask came to clear new pages more cheaply, and both rows rose
  by 23 when `msg_info`, which roottask asks once for each map and unmap,
  came to report whether the request is still the caller's own. The map fell
  from 132259 to 132209 and the unmap from 62806 to 62785 when libc's signal
  mask came to be kept as a base and scopes, a change that adds no work on
  either path; padding libc's signal state or adding code that never runs at
  roottask's start does not move them, and which of that change's effects on
  roottask's own run does was not found. They fell to 114690 and 51016 when the
  walks of a process's anonymous memory came to read each run once. The map fell
  to 109331 when roottask stopped formatting trace messages below `-vv`. They
  rose by 2 and 4 when an object's mappings came to hold a reference on it. They
  fell from 109337 to 90711 and from 51026 to 38893 when roottask came to find
  the range through an index of that memory. Every sample maps the range the
  sample before it unmapped, outside the bracket; with a new 2 MiB region for
  each sample the 1 MiB map read counts that moved by a few instructions from
  one sample to the next (537311 to 538775 over forty) and never settled, so a
  map into a region that needs a new page table is not this row's. With these
  rows the work of a page-table change is blocking in instructions, while the
  wall-clock ceiling of its hold ("pte span" blocks) stays observation-only.
- round trip to another process (`process-switch-roundtrip`): the direct round
  trip to a server in a process of its own, the probe started again with
  `--switch-server`, so each sample switches the address space twice
  (`as_switch`): 100 no-ops added to `as_switch` raised this row by 200, and
  the same-process round trip not at all. It reads below that row (5984),
  whose server runs another loop, so the difference between the two is not
  the cost of the switch. The client's row and the server are kept out of
  line (`noinline`): inlined into `main`, the measured send took a register
  spill and reload whenever `main` grew. Every measured send, its echo and the
  server's replies are checked, the echo outside the bracket into a buffer
  filled with a nonzero byte first, so that a short reply fails. A watchdog
  thread, armed once the spawn has returned and until the server's exit, kills
  a server that stops answering, which fails the send waiting on it and the
  row; a spawn request that roottask never answers is not covered.
- map and unmap beside kept mappings (`map-unmap-kept-32`,
  `map-unmap-kept-200`): a 4 KiB anonymous `mmap` and its `munmap` by a process
  that keeps 32, or 200, other one-page mappings below it, alternately writable
  so that none merge. roottask keeps a process's anonymous memory as one list in
  address order and finds the first run of a request through an index by offset
  (`struct pmem_index`, `servers/roottask/mem/mm-memobj.c`), so the two rows are
  69397 and 71687: 14 instructions for each further mapping, or 21 when the page
  lies below the kept ones, whose index entries then move. Before the index each
  request walked the list from the head, and the first row read 217169, about
  3690 for each mapping kept. A sample of either row takes about 0.14 ms, under
  the 1 ms clock period. Both rose by 1, and `pte-map-256k` fell by 38 and
  `pte-unmap-256k` by 21, when the boot archive lost its debug data. Those two
  rose by 39 and 21 when libc's own calls came to be bound at link time, which
  made `libc.so` smaller. That is the size of the image and not more work on
  the path: 4 KiB of unused data in the larger `libc.so` raises them by the
  same, and 4 KiB of unused constants in the smaller one takes it back.
  They fell to 61250 and 63540, and `pte-map-256k` and `pte-unmap-256k` from
  90712 to 84180 and from 38893 to 35637, when roottask came to ask the kernel
  for what it needs of a run of pages in fewer calls: 36 private calls for the
  4 KiB pair where there were 48.
  When the kernel's `memmove`, which `memcpy` calls, came to move whole words
  where both ends share alignment, these two rows fell by 5010, `pte-map-256k`
  by 1670 and `pte-unmap-256k` by 3340: 1670 for each record of a process that
  roottask asks the kernel for (`kext_proc_query`). `signal-self` fell by 4106
  and the donating round trip by 44 in the same change.
  When roottask came to keep its process slots in chunks, each lookup of a slot
  came to load the address of its chunk first: `pte-map-256k` rose by 25, to
  82535, `pte-unmap-256k` by 67, to 32364, and both rows here by 155, to 56395
  and 58685.
  They fell to 54539 and 56829, `pte-map-256k` to 80226, `pte-unmap-256k` to
  30289 and `signal-self` from 15563 to 15326, when a copy between the kernel and
  a user buffer stopped saving a jump buffer.

  The index is a sorted array of 16 bytes an entry in roottask's fixed heap. It
  doubles when full, up to 1023 entries (16 KiB; 31 in a `CONFIG_DEBUG_INJECT`
  image), halves below a quarter, and is freed with the object's last run; an
  object that never had a second run has none. At its largest, or when the heap
  has no room, it drops every other entry, and a walk that passes 16 runs
  without one adds one. 200 mappings take a block of 4 KiB.
  At one hart, with 200 and with 2000 mappings kept, `kheap.used_bytes`,
  `roottask.heap_used` and the fall of `pa.free_bytes` (835584 and 8351744
  bytes) are the same with the index and without: its blocks came from heap
  roottask had taken already.
- signal to the calling thread (`signal-thread-self`): `pthread_kill` of the
  calling thread, which runs the handler, here one that counts its runs, before
  it returns. The bracket therefore holds the whole delivery, which
  `signal-self` leaves out, and the system thread has no part in it: the count
  settles where that row's wait does not. It fell from 2670 to 1727 when
  `drain_sync` came to find the next deliverable signal from the pending set and
  the mask as one word. Before that it tested each signal number in turn, here
  in the pass over what is left that follows the delivery. Binding libc's own
  calls at link time brought it to 1676. It rose by 6, to 1682, when
  `drain_sync` began to read the calling thread's TLS flag of a thread on its
  way out of `pthread_exit` on each call while the system thread is present, in
  place of a count of such threads that skipped the test while it was zero.
  It rose to 1710 when each signal's mask came to take its latest edit
  whatever order the handler and wait scopes opened in: the handler's block of
  its own signal is now an edit that takes that signal's next place in the
  order, in a walk over the signals it names. The scope's open sets those
  signals in the mask in force without working it out again, as its edits are
  each the latest, and the close that leaves no scope open takes the base's
  mask as it is.

- timer wheel rows: `__timer_settime` on a `SIGEV_NONE` timer with 1, 16, 128
  and 1024 other timers armed far behind it. Disarming the earliest timer
  rebuilds the cached earliest deadline by a walk that stops at the first
  hardware timer of each of the wheel's sorted slots, so its count does not
  grow with the armed count (816 with 1 other armed, 828 with 16, 128 and
  1024); disarming a timer behind the others walks nothing and costs 739 at
  any load. The arm rows put a timer in the middle of the others, which the
  sorted insert reaches by a walk from the slot's ends, so they grow (934,
  970, 1222, 3184), and all four are gated. The wheel has four slots and
  never grows, so the insert walk is linear in the armed count. The wheel
  picks a deadline's slot by its nanosecond bits from the clock period's bit
  length up (a slot of 1048576 ns here), so the rows fix their deadlines in a
  period of four slots: the far-behind timers count from a first deadline on a
  multiple of that period, so the row with 1 other arms into that timer's
  slot, and a deadline taken from "now" is armed after a wait for one place in
  it (`wheel_sync` in the probe). Before that the place followed the boot
  time, which every change to the image moves: a shift of the probe's start by
  0 to 3.5 ms then read the earliest disarm with 1 other armed at 909 or 902, with
  16 to 1024 at 921 or 922, and the arm rows for 128 and 1024 at 1298 to 1316
  and 3314 to 3332; with the wait, eight starts across the period read the
  same on every row. The armed count is the probe's plus the few timers the
  system holds, the same on every run of one build. Those few change a few
  seconds into the boot: with one timer of the probe's armed, which of the
  wheel's slots hold a timer depends on theirs, and a probe started 3.5 s or
  more after boot read the earliest disarm at 902 and the timed wait at 9293.
  The rows finish 1.8 s into the boot, and a boot held back 2.7 s still reads
  the same; the phase wait is skipped in warmup and for a deadline behind the
  loaded set to keep them that early. A disarm sample that reads no more than
  the disarm of a timer behind the others is dropped, because a timer the
  system holds came due before the probe's and it was not the earliest at its
  disarm; the rows are judged on the samples left. The clock interrupt that
  fires a timer runs the same rebuild; it is not gated, because the count it
  adds moves by tens of instructions with where the interrupt lands against
  the time counter's step (the lowest of forty samples is printed as an `info`
  line). Timer Wheel Coupling below reads them.
- same-slot insert row: `__timer_settime` arming a `SIGEV_NONE` timer into
  the middle of 1024 others that all share its slot (their deadlines a wheel
  period apart), the longest sorted insert at the most timers the gate arms:
  the search runs from both ends of the slot and meets in its middle, about
  512 steps. It costs 10145, against 3184 for the same 1024 spread over the
  four slots (`timer-arm-middle-1024`).
- timer expiry rows: the three segments of the clock interrupt's `timer_expiry`,
  all with interrupts off, each gated on its own. The kernel reads `instret`
  around each segment itself on the instruction-count boot (only when the boot
  line carries `rtmux.icount=`) and keeps the raw counter deltas, which the
  probe divides by its calibrated counter scale, with the slots and timers the
  walk visited and the timers it fired, for the last expiry that fired a timer
  (`timer.expiry.*` in `/sys/kstats`, docs/kstats.md); the probe reads that
  record after each sample and prints the visits as an `info` line. `walk` runs
  from just after the wheel lock is taken to the rebuild, `recompute` is the
  rebuild of the cached earliest deadline and the backlog flag, still under the
  lock, and `drain` the delivery of the recorded fires after the unlock, through
  the end of the batch, which retakes the lock briefly (`timer_batch_done`); the
  walk's own lock entry and exit are in none of them. The burst rows arm 51
  timers at one deadline, the most one interrupt fires (the walk stops at its
  fire cap after the 51st), with a pacing timer due 100 us before them in the
  same slot, so the burst's expiry starts at that slot and visits only it: 1
  slot, 51 timers, 51 fires. The rotation rows sleep 20 ms with the 1024 timers
  of the arm rows in all four slots, so the expiry that ends the sleep finds
  every slot due: 4 slots, 5 timers (the sleep's timeout and the far timer at
  each slot's head), 1 fire; an anchor timer 400 us after the sleep's deadline,
  disarmed as soon as the probe wakes, keeps that slot occupied, so the earliest
  timer is found in the first slot the rebuild reads. The periodic rows are the
  burst with an interval of about a second on each of the 51 timers, so each
  fire also puts its timer back on the wheel inside the walk (`timer_rearm`, a
  sorted insert into the slot a second on, which holds the timers that fire put
  back before it and the row's far timer of that slot; a system timer due later
  in that slot adds about 17 a fire, 12400 in all, so the samples take the three
  slots with a far timer in turn): 1 slot, 51 timers, 51 fires,
  and a walk of 11512 against 6526, about 98 more a fire. The rebuild reads
  every slot of every queue with timers, and its count moves with the slots
  occupied, the `CLOCK_SOFTTIME` timers at their heads it reads past and how
  often its running minimum falls; left to the system's own timers, those moved
  with the boot (the periodic rebuild rose from 83 to 84 with no change to the
  kernel when roottask came to keep a static reserve for listing a parent's
  children). So the burst rows arrange them as the rotation rows do: a far timer
  stands in each of the three slots other than the burst's for the whole row,
  and an anchor timer due 50 us before the end of the burst's slot keeps that
  slot occupied, so the earliest timer can sit in the first slot the rebuild
  reads; the probe disarms it once the record is read, and an anchor that fires
  first replaces the record, whose sample the fire count then drops. The record
  keeps what the rebuild read, counted by a second walk after the rebuild's
  segment with the lock still held, on the instruction-count boot alone
  (`timer.expiry.rebuild_slots`, `rebuild_entries`, `rebuild_lowers`), and a
  sample is dropped unless it is that shape: 4 slots, 4 timers, one fall, the
  minimum taken in the first slot read. The shape does not say which timer gave
  the minimum, the anchor or a system timer at that slot's head, but the
  rebuild's count depends on the shape alone. With them, a roottask that arms a
  3.7 ms periodic timer of its own at start reads the burst, periodic and
  rotation rebuilds unchanged at 95, 95 and 93, where without them it moved the
  burst rebuild from 77 to 84 and took the periodic rebuild through three shapes
  within one run. That timer still moves rows the arrangement does not cover:
  the rotation walk read 294 against 292 with the same visits, the
  earliest-timer disarm rows did not settle and the early timed waits read 9060
  against 9280. Adding the second walk moved the walk rows by 1 (2 for the
  rotation) and the rotation rebuild by 1 down, with no work added inside the
  segments: it changes how `timer_expiry` is compiled around them. The probe
  reads the record before and after each sample, and a sample is dropped unless
  a newer expiry was published (two for a burst: its pacing timer's and its
  own), no timer was armed on a queue other than the current monotonic one as
  the expiry began (`timer.expiry.others`, counted before the walk's segment
  starts), so every slot visited is of that queue, the walk had exactly the
  shape the row arranged (1 slot and 51 timers for a burst, 4 slots and 5 timers
  for a rotation) with its fire count, and the record did not change while it
  was read. The record costs the clock interrupt that fires a timer 95 more
  instructions on this boot (the `info` line with one other armed rose from 1730
  to 1825, the others from 1742 to 1837): the counter reads and the stores of
  the record, and the count of the timers on the other queues, which runs before
  every walk, outside the segments. The second walk adds its own cost to that
  interrupt, which depends on what the rebuild read, so those lines now read
  1929, 1983, 1961 and 1983. On any other boot the counter reads are skipped.
  The delivery segment ends with the end of the batch (`timer_batch_done`): the
  call, a wheel-lock round trip with interrupts already off, and the loads and
  stores of the batch count and the reservations owed. The counter reads are
  compiler barriers, so no load or store of the expiry moves across one into
  another segment or out of all of them.

Paths with no row of their own:

- `channel_lend_pending`: the donating and the notification round trips call
  it once a sample (a send or a notification that finds the server outside its
  receive), so they gate it; 1000 no-ops added to it raised those two rows by
  1000 and no other row.
- a user page fault: there is no demand paging, and an anonymous page is mapped
  at `mmap` with its accessed and dirty bits set, so a store to a fresh one
  takes no fault. The one fault a mapped page takes is the first store to a
  tracked shared file mapping (`user_fault_stale`), and only on a hart that
  leaves the dirty bit to software (Svade), which depends on the emulated hart
  and its firmware settings, not on the kernel; no server in the boot image
  serves a file that can be mapped shared and writable, either.
- the idle loop's pick (`idle_pick_thread`): 1000 no-ops added to it moved no
  row, so the thread create and join row does not reach it. A separate
  measurement does, a create and join by a thread at the default priority under
  an instruction-counting QEMU plugin: 38442 instructions while the pick tested
  every priority level from the top, and 31149 once the pick started at the
  highest ready one.
- an interrupt to its IST: `interrupt_ist_fire` exists only with
  `CONFIG_DEBUG_INJECT`, which the configuration the gate pins (`config-hash`)
  leaves off, and the probe has no device interrupt it can raise.

The yield, message and semaphore rows rose by 8, 4 and 4 (the donating row by 8)
when the kernel's tick-to-nanosecond conversion changed from a multiply by an
integer nanoseconds per tick, which is 1.6 percent off at 24 MHz and zero above
1 GHz, to a shift and high-half multiply (`arch_timer_now_ns`,
`core/timebase.h`): two more instructions on each read of the clock, which the
paths above make two or four times.

The yield and message brackets span a blocked endpoint, so they count the
peer's executed instructions between the two reads of the sender; they are
whole round trips, not the kernel's share alone, and the peer runs the same
code on every sample. The message row sends 8 bytes, which the kernel carries
in its short-message buffer: it covers the ordinary transfer path, not the
matched-long-send path of SMP.

`scripts/icount-gate-check.py` compares each printed row with its block below.
The count must equal `max-count`: more is extra work, fewer means the baseline
is stale and must be updated in the same change. The block's `config-hash`
(sha256 of `.config`), `compiler` and `clock-shift` must be those of the run,
or the baseline is refused rather than compared. A row the guest prints that
has no block, or a block whose row is missing, fails.

The gate has no percentage slack: a count above `max-count` fails, so an
`ipc-roundtrip` that rises by even one instruction fails, well inside any 2
percent tolerance (2 percent of 6312 is 126). A count below it fails too, until
the baseline is lowered. `budget-count` is only the outer
ceiling and equals `max-count` today. To re-baseline after an intended change,
run `make check-icount-gate`, copy the printed count into the row's `max-count`
and `p99-count` (and `budget-count` when the ceiling moves with it), add a line
to the list above saying what the change cost, and commit both in the same
change. A rebuilt toolchain or `.config` changes `compiler` or `config-hash`;
refresh those from the run too.

Every row of the table at the top carries a gate label, either `gated: <class
of an rt-budget block>` or `observation-only: <why>`;
`scripts/rt-budgets-check.py` fails a row with neither, and fails a `gated`
label whose block does not exist or carries no `gate-row`.

```rt-budget
class: Null kernel call instruction count
unit: count
gate-row: null-kcall
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2 and 11.0.2, same counts) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 526
p99-count: 526
budget-count: 526
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Yield round trip instruction count
unit: count
gate-row: yield-roundtrip
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2 and 11.0.2, same counts) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 2195
p99-count: 2195
budget-count: 2195
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Direct message round trip instruction count
unit: count
gate-row: ipc-roundtrip
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 5984
p99-count: 5984
budget-count: 5984
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Direct message round trip, server below the client, instruction count
unit: count
gate-row: ipc-donate-roundtrip
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 7609
p99-count: 7609
budget-count: 7609
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Notification send and receive instruction count
unit: count
gate-row: notification-roundtrip
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2 and 11.0.2, same counts) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 2874
p99-count: 2874
budget-count: 2874
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Semaphore wait and post between two threads instruction count
unit: count
gate-row: sync-roundtrip
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 5419
p99-count: 5419
budget-count: 5419
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timed semaphore wait satisfied before its timeout, one far-future timer armed, instruction count
unit: count
gate-row: timed-wait-early-1
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 8893
p99-count: 8893
budget-count: 8893
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timed semaphore wait satisfied before its timeout, 256 far-future timers armed, instruction count
unit: count
gate-row: timed-wait-early-256
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 8893
p99-count: 8893
budget-count: 8893
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Channel create and destroy instruction count
unit: count
gate-row: channel-create-destroy
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 2674
p99-count: 2674
budget-count: 2674
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Message queue send and receive instruction count
unit: count
gate-row: mqueue-roundtrip
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 889
p99-count: 889
budget-count: 889
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Connection attach, detach and reap instruction count
unit: count
gate-row: connection-lifecycle
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 7487
p99-count: 7487
budget-count: 7487
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Connection attach and detach on one channel instruction count
unit: count
gate-row: connection-reuse
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 3560
p99-count: 3560
budget-count: 3560
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Connection attach, capability mint and detach instruction count
unit: count
gate-row: connection-cap
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 4779
p99-count: 4779
budget-count: 4779
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Thread create and join instruction count
unit: count
gate-row: thread-create-join
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 31568
p99-count: 31568
budget-count: 31568
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Contended mutex wait and wake instruction count
unit: count
gate-row: mutex-blocked-roundtrip
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 6595
p99-count: 6595
budget-count: 6595
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Stepped message transfer instruction count
unit: count
gate-row: ipc-stepped-copy
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 179667
p99-count: 179667
budget-count: 179667
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Reply-blocked client claim instruction count
unit: count
gate-row: ipc-reply-claim
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 8426
p99-count: 8426
budget-count: 8426
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Direct message round trip of 64 bytes instruction count
unit: count
gate-row: ipc-copy-64
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 6068
p99-count: 6068
budget-count: 6068
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Direct message round trip of 1024 bytes instruction count
unit: count
gate-row: ipc-copy-1024
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 7441
p99-count: 7441
budget-count: 7441
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Direct message round trip of 4096 bytes instruction count
unit: count
gate-row: ipc-copy-4096
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 9361
p99-count: 9361
budget-count: 9361
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: First FP instruction of a new thread instruction count
unit: count
gate-row: fpu-first-use
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 633
p99-count: 633
budget-count: 633
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Signal sent to the process itself through roottask instruction count
unit: count
gate-row: signal-self
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 15326
p99-count: 15326
budget-count: 15326
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Semaphore round trip on a shared sync chain instruction count
unit: count
gate-row: sync-roundtrip-shared-chain
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 5433
p99-count: 5433
budget-count: 5433
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Anonymous mmap of 256 KiB instruction count
unit: count
gate-row: pte-map-256k
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 80226
p99-count: 80226
budget-count: 80226
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Anonymous munmap of 256 KiB instruction count
unit: count
gate-row: pte-unmap-256k
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 30289
p99-count: 30289
budget-count: 30289
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Message round trip to another process instruction count
unit: count
gate-row: process-switch-roundtrip
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 5652
p99-count: 5652
budget-count: 5652
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Anonymous mmap and munmap beside 32 kept mappings instruction count
unit: count
gate-row: map-unmap-kept-32
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 54539
p99-count: 54539
budget-count: 54539
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Anonymous mmap and munmap beside 200 kept mappings instruction count
unit: count
gate-row: map-unmap-kept-200
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 56829
p99-count: 56829
budget-count: 56829
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Signal sent to the calling thread within libc instruction count
unit: count
gate-row: signal-thread-self
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 1710
p99-count: 1710
budget-count: 1710
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer disarm of the earliest timer, 1 other armed, instruction count
unit: count
gate-row: timer-disarm-earliest-1
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 816
p99-count: 816
budget-count: 816
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer disarm of the earliest timer, 16 others armed, instruction count
unit: count
gate-row: timer-disarm-earliest-16
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 828
p99-count: 828
budget-count: 828
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer disarm of the earliest timer, 128 others armed, instruction count
unit: count
gate-row: timer-disarm-earliest-128
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 828
p99-count: 828
budget-count: 828
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer disarm of the earliest timer, 1024 others armed, instruction count
unit: count
gate-row: timer-disarm-earliest-1024
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 828
p99-count: 828
budget-count: 828
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer disarm of a timer behind 1024 others, instruction count
unit: count
gate-row: timer-disarm-late
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 739
p99-count: 739
budget-count: 739
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer arm into the middle of 1 other, instruction count
unit: count
gate-row: timer-arm-middle-1
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 934
p99-count: 934
budget-count: 934
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer arm into the middle of 16 others, instruction count
unit: count
gate-row: timer-arm-middle-16
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 970
p99-count: 970
budget-count: 970
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer arm into the middle of 128 others, instruction count
unit: count
gate-row: timer-arm-middle-128
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 1222
p99-count: 1222
budget-count: 1222
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer arm into the middle of 1024 others, instruction count
unit: count
gate-row: timer-arm-middle-1024
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (11.0.0) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 3184
p99-count: 3184
budget-count: 3184
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer arm into the middle of 1024 others in its slot, instruction count
unit: count
gate-row: timer-arm-same-slot-1024
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 10145
p99-count: 10145
budget-count: 10145
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer expiry walk, a burst of 51 fires, instruction count
unit: count
gate-row: timer-expiry-burst-51-walk
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 6526
p99-count: 6526
budget-count: 6526
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer expiry deadline rebuild after a burst of 51 fires, instruction count
unit: count
gate-row: timer-expiry-burst-51-recompute
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 95
p99-count: 95
budget-count: 95
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer expiry delivery of a burst of 51 fires, instruction count
unit: count
gate-row: timer-expiry-burst-51-drain
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 3998
p99-count: 3998
budget-count: 3998
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer expiry walk of a burst of 51 periodic fires, instruction count
unit: count
gate-row: timer-expiry-periodic-51-walk
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 11512
p99-count: 11512
budget-count: 11512
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer expiry deadline rebuild after a burst of 51 periodic fires, instruction count
unit: count
gate-row: timer-expiry-periodic-51-recompute
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 95
p99-count: 95
budget-count: 95
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer expiry delivery of a burst of 51 periodic fires, instruction count
unit: count
gate-row: timer-expiry-periodic-51-drain
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 3998
p99-count: 3998
budget-count: 3998
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer expiry walk of a full wheel rotation, 1024 armed, instruction count
unit: count
gate-row: timer-expiry-rotation-1024-walk
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 292
p99-count: 292
budget-count: 292
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer expiry deadline rebuild after a full wheel rotation, 1024 armed, instruction count
unit: count
gate-row: timer-expiry-rotation-1024-recompute
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 93
p99-count: 93
budget-count: 93
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

```rt-budget
class: Timer expiry delivery after a full wheel rotation, 1024 armed, instruction count
unit: count
gate-row: timer-expiry-rotation-1024-drain
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate --keep-logs
config-hash: sha256:3f27a1f264f0710a3a6f6f41513c6e68850a1043e6031e4478f3b7495229e89c
compiler: riscv-none-elf-gcc (xPack GNU RISC-V Embedded GCC x86_64) 15.2.0
clock-shift: 1
target: qemu-system-riscv64 (8.2.2) virt, 1 vCPU, 256M, TCG single-thread, -icount shift=1
platform: qemu-only PB-TIMER-RDTIME
opensbi: QEMU bundled default (-bios default)
kernel-git-sha: unknown
samples: 10
max-count: 589
p99-count: 589
budget-count: 589
histogram-artifact: build/lkl-logs/icount-gate-1.log
```

## Timer Wheel Coupling

The timer wheel is two queues of four slots each, one for monotonic timers
and one for time-of-day timers, under one lock (`timer_wheel_slock`, which
disables interrupts), and the boot hart owns the hardware timer, so a timer
armed on any hart is fired by the boot hart's clock interrupt. The probes arm
monotonic timers, so the walks and the sharing measured here are those of the
monotonic queue and of the lock the two queues share. Two things are measured here: what the walks in
`kernel/time/timer-core.c` cost in instructions at growing armed counts, and
what a thread that works the wheel does to the wake of a timer on another hart.
No kernel behaviour was changed to take either.

### The walks, in instructions

The gate rows above count instructions on the one-hart instruction-count clock,
so they are exact and repeat. The walk that rebuilds the cached earliest deadline
(`timer_recompute_deadline`) runs under the wheel lock with interrupts off when
the earliest timer is disarmed (`timer_deactivate_locked`), when a TOD step
refreshes the deadlines, and in the clock interrupt after any timer fires
(`timer_expiry`). Its cost is the row for the earliest timer less the row for a
timer behind the others (739 instructions: the call, the lookup and the
unlink). Each slot is kept sorted, so the walk stops at a slot's first entry
that is not `CLOCK_SOFTTIME`; it reads at most a few entries of each of the four
slots, whatever the armed count:

| Armed timers besides the one disarmed | 1 | 16 | 128 | 1024 |
| --- | --- | --- | --- | --- |
| Disarm of the earliest timer | 816 | 828 | 828 | 828 |
| The walk alone | 84 | 90 | 90 | 90 |
| Arm into the middle | 934 | 970 | 1222 | 3184 |
| Clock interrupt that fires a timer (lowest of 40, not gated) | 1929 | 1983 | 1961 | 1983 |

The walk no longer grows with the armed count: 84 instructions with 1 other
armed and 90 from 16 to 1024, the difference being the slots that hold a timer.
The clock interrupt that fires a timer runs the same walk, and on this boot also
counts what the rebuild read, whose cost moves with the slots it reads.
It still reads past the `CLOCK_SOFTTIME` timers at the head of a slot, which the
probe arms none of. The sorted insert grows by about 2 instructions per armed
timer (2.2 from 1 to 1024), since it searches one slot of four from both ends.
The search ends from whichever end reaches the place first. These rows once
moved between builds (by 18 at 16 and 1024 timers, and 1298 against 1304 at 128
on a local build and the CI runner's), because the probe's deadlines took their
place in the wheel's period from the boot time; they are gated since the probe
fixed that place. The insert is linear, because the wheel does not grow
(`timer_insert` keeps its four slots and "accepts longer slot walks").
The clock interrupt that fires a timer ends its fire batch under the wheel
lock (`timer_batch_done`, a lock round trip with interrupts already off, for
the reservations of timers freed while the batch was pending), which took that
row from 1671 and 1683 to 1730 and 1742, and keeps the expiry record below,
which took it on to 1825 and 1837, and the count of what the rebuild read
(instruction-count boots only, varying with what it read) to 1929 to 1983.

The lock hold of the walk is its instruction count plus the few dozen of the
disarm that surround it, all with interrupts off. QEMU's instruction clock does
not say how long that is on a core. An estimate, not a measurement: at one
instruction per cycle on a 1.2 GHz in-order core, the 90-instruction walk is
under 0.1 us, and a cache miss on each of the four slots' first entries (30
cycles each from L2) adds about 0.1 us. The walk of every armed timer it
replaces was about 10 us at 1024 timers, or 35 us if every timer missed the
first-level cache. That needs the FU740 run before it is a figure.

### The clock interrupt's expiry, by segment

`timer_expiry` runs in the boot hart's clock interrupt with interrupts off from
start to end, in three segments, and each has an instruction ceiling of its
own: the `timer-expiry-*` gate rows above, on the one-hart instruction-count
clock. The rows bound the fixtures they measure, all on the monotonic queue: a
full rotation of its four slots with one fire, and bursts of 51 one-shot or
periodic fires in one slot. The walk visits at most every slot of each queue it
walks, examines in each slot the timers due and the first that is not, and stops
the whole walk at its 51st fire (`timer_expiry`; a pending top-priority wakeup
stops it sooner) and shortens the next interrupt to `TIMER_BACKLOG_DELTA_NS`
(100 us) to fire the rest, unless the boot hart goes idle first. The idle
reprogram ignores that flag and sleeps to the next deadline it knows of, which
leaves out `CLOCK_SOFTTIME` timers, for at most `IDLE_MAX_SLEEP_NS` (50 ms): a
due timer of another clock still brings the interrupt within 100 us, but due
`CLOCK_SOFTTIME` timers left alone wait up to 50 ms. The idle path behaved so
before these rows. The rebuild reads each
slot's first timer that is not `CLOCK_SOFTTIME`, so it reads past
`CLOCK_SOFTTIME` timers at a slot's head, which no row arms. The delivery
sends the fires the walk recorded, at most 51.

| Segment | Lock | Burst of 51 fires | Full rotation, 1024 armed |
| --- | --- | --- | --- |
| Walk (slots, timers, fires) | wheel lock held | 6526 (1, 51, 51) | 292 (4, 5, 1) |
| Earliest-deadline rebuild (slots, timers, lowers) | wheel lock held | 95 (4, 4, 1) | 93 (4, 4, 1) |
| Delivery of the recorded fires | released, then retaken briefly at the end of the batch | 3998 | 589 |

The burst's walk is about 128 instructions a fire: each fire unlinks the timer,
records its event and retires it, and the deliveries cost about 77 more each
(`SIGEV_NONE`, which readies nothing; a fire that readies a thread costs the
ready path, which the rotation's one fire, the sleep's own timeout, shows at
589). The rotation's walk is 292 for four slots and five timers, about 16 for
each slot passed without a fire. An extrapolation, not a measured row: the
cap's 51 one-shot fires in the last slot of a full rotation of both the
monotonic and the time-of-day queue would be about 6.6 thousand instructions,
then the rebuild, then 51 deliveries. No row walks both queues, so the
time-of-day transition and the second queue's traversal are not measured, and
the rows do not bound that walk. For periodic fires the measured burst alone
is 11512 (`timer-expiry-periodic-51`). Two kinds of work are outside the
measured shapes and add to a walk:

- Retained queues. A clock-period change made while a queue holds timers
  (`timer_period`, `new_period`) chains a new queue in front of it, and the
  old one stays on the chain until its timers are gone. Each such queue adds a
  walk of its own four slots, at about 16 instructions a slot passed, and its
  fires count toward the same cap. Repeated changes with timers armed at each
  period leave one queue per change; no row arms one.
- Interval reinsertion. A periodic fire puts its timer back on the wheel inside
  the walk (`timer_rearm`, the sorted `timer_insert` into the slot of its next
  deadline), so each fire also pays an insert that grows with the timers in
  that slot. The periodic burst pays about 98 more a fire, into a slot holding
  the burst's own timers and one far timer (11512 against 6526); into a slot
  shared with
  1024 others an insert is up to 10145 (`timer-arm-same-slot-1024`), so 51
  periodic fires there could add about half a million instructions with
  interrupts off.

Arming is the part of the wheel that still grows with the armed count. The
sorted insert walks one slot from both ends, so its worst case is the middle of
a slot that holds every armed timer: 10145 instructions with 1024 in one slot
(`timer-arm-same-slot-1024`), about 10 a timer passed, under the wheel lock
with interrupts off in a kernel call. That row is the bound and the insert is
left as it is. Every structure that keeps a slot sorted in a list walks it; one
that does not walk (a tree or a heap per slot, or more slots) is the per-hart
wheel redesign, and adding slots alone moves cost from the insert to the
rebuild and to a full rotation, which run in the clock interrupt and read every
slot. A cheaper search step (the search checks both links of the two timers
it reaches at each step, `CHECK_LINKAGES`) would shorten the walk without
bounding it.

### Lateness on another hart

`tests/userland/rt-latency/timer-coupling` (`scripts/qemu-regress.sh --mode
timer-coupling`, four harts, instruction-count clock) sleeps on cpu1 to absolute
deadlines 500 us apart, 400 wakes, and records lateness. Another thread arms a
timer and disarms it in a tight loop: `early` arms a timer 100 us ahead, the
earliest of the wheel unless the sleeper's or a system timer is due sooner
(a disarm rebuilds the cached earliest deadline only when the timer it removes
holds that deadline, and an arm earlier
than the cached one moves the hardware deadline, which from cpu2 means a clock
kick, `IPI_CLOCK_LOAD`, to the boot hart; an arm that is not earlier sends
none), `late` arms one behind the others (the same lock round trips, no walk
and no kick), `lock` makes the same two kernel calls a round as `late` but
reads its timer without a buffer (`__timer_info`), which takes and drops the
process's timer table lock (`vec_slock`) and touches no wheel state, and `spin`
only burns its hart in user mode. The `lock` kind matches `late` in kernel
entries only, not in work: each `late` call (`__timer_settime`) also copies in
its time, computes the deadline, takes its own timer's lock (`tip->lock`, which
no other hart touches) and the wheel lock, and inserts into or unlinks from the
queue, while a `lock` call takes only `vec_slock` for a short lookup. The one
lock `late` shares with the cpu1 sleeper is the wheel lock, but the control
does not separate contention on that lock from the rest of the arm and disarm
path. The `lock` loop makes 66,600
rounds a case against 46,800 for `late cpu2`, so it enters the kernel more
often, not less. Every timer here is on `CLOCK_MONOTONIC`; the time-of-day
queue shares the wheel lock but is not exercised. The wheel holds the given
number of timers that never come due. p99 of the lateness in microseconds.

A repeat of one binary gives identical figures, but a different build or kernel
command line changes the interleaving of the harts, so one run is one
deterministic and arbitrary schedule; even a rebuild of the same source with
another commit id in its version string reads differently. The table therefore
gives, for each cell, the median of the p99 over 42 schedules and, in brackets,
the lowest and highest p99 of those 42: one build of the probe with the `lock`
kind (the source of this section's commit, `configs/defconfig`), booted with a
padding argument of 0 to 41 characters added to the kernel command line
(`rtmux.pad=`, which nothing reads), on QEMU 8.2.2, with the image opened
read-only (`EMU_QEMU_OPTS=-snapshot`, which reads the same as without it) so two
guests ran at once. The deadlines are absolute and more than one period (500 us)
of lateness leaves the next one already past, so that wake returns at once and
is recorded late by the accumulated amount: a p99 above one period may include
such catch-up wakes, and the probe does not distinguish catch-up wakes from the
other samples. The kernel measured is one whose clock-interrupt timer expiry has
no instruction ceiling or expiry record of its own, whose free of a timer with a
notification reservation waits for other harts' undelivered fire batches, and
whose TLB shootdowns wait for every target hart without limit. A change to any
of these changes the interleaving, so a kernel that differs in any of them needs
the sweep taken again before its figures are compared with this table.

| Armed timers | none | spin cpu2 | lock cpu2 | late boot | late cpu2 | early boot | early cpu2 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 35 (35-35) | 57 (57-230) | 57 (57-317) | 147 (38-204) | 119 (119-459) | 22 (21-32) | 197 (120-515) |
| 16 | 35 (35-35) | 57 (57-262) | 57 (57-149) | 147 (32-211) | 119 (119-393) | 120 (120-122) | 455 (337-518) |
| 128 | 35 (35-14251) | 57 (57-121) | 57 (57-348) | 149 (146-259) | 119 (119-440) | 120 (120-121) | 431 (336-513) |
| 1024 | 35 (35-7119) | 58 (57-347) | 57 (57-174) | 149 (146-230) | 139 (119-362) | 120 (120-122) | 408 (343-526) |

The same 42 schedules of the unmodified tree (without the `lock` kind) read the
other columns within the spread between schedules: `none` 35, `spin cpu2` 57,
`late boot` 147 to 149, `late cpu2` 119 at every armed count (119 to 459),
`early cpu2` 300 to 457. Only `early boot` moved with the build: 20 to 22 at
every armed count there, 120 at 16 armed timers and more here, so the column is
a property of the schedule more than of the disturber.

What the figures show and do not show:

- A thread that arms and disarms a timer on cpu2 makes a timer on cpu1 late only
  when its calls arm and disarm on the wheel. `lock cpu2` reads the `spin cpu2`
  floor (a median of 57 us in every cell; at most 60 us in 127 of its 168 runs,
  as against 124 for `spin cpu2`), while `late cpu2` reads at least 119 us in
  all 168 runs and above `lock cpu2` in 164 of the 168 pairs of the same
  schedule and armed count. Entering the kernel at that rate, a short lock hold
  with interrupts off, and the emulator's scheduling of a busy hart are not the
  cause: the wheel's arm and disarm path is. That path is more than the shared
  lock (the copy-in, the deadline, the timer's own lock, which no other hart
  takes, and the queue insert and unlink all run in it), and this probe leaves
  open how much of the lateness is contention on the wheel lock itself and how
  much is the longer kernel path, whose different instruction stream can move
  when the emulator runs the other harts.
- The lateness recorded here before (0.57 to 0.89 ms p99 in every run of the
  `late cpu2` and `early cpu2` columns) was mostly the tick and not the queue.
  The tree before "Expire an overdue timer kicked in user mode soon" reads, over
  8 of the same schedules, `late cpu2` 734 to 744 and `early cpu2` 738 to 808
  (cell medians, every run above 0.6 ms), and with that change alone merged 119
  and 312 to 455. A clock kick that reached the boot hart after the deadline it
  announced armed the timer a whole tick ahead; the change arms the short
  overdue delta instead. It also moved `spin cpu2` from 35 to 57 us.
- What is left goes with the wheel's arm and disarm path: `late cpu2` adds 62 us
  to the `spin cpu2` floor (119 against 57) in most runs, up to 459 us, and
  exceeds 250 us in 37 of 168 runs. `early cpu2` makes about 31,000 rounds a
  case, and those of its arms that are earlier than the cached deadline also
  kick the boot hart; how many did is not counted. It reads 197 to 455 us, above
  250 us in 144 of 168 runs. On the boot hart the disturber sends no kick; there
  `late boot` reads 147 to 149 us and `early boot` at most 122 us, an order this
  probe does not explain. How much of `early cpu2` is the kicks and how much the
  arm and disarm path is not separated here.
- The wake was not split into stages (clock interrupt to expiry, expiry to the
  ready, ready to run): that needs the kernel's trace ring, whose build changes
  the schedule being measured.
- The walk change and the overdue rearm in `idle_dispatch` were attributed on
  the earlier tree, with the same 42 schedules: reverting either left the cpu2
  columns within 6 us (`late`) and 32 us (`early`, except at 1024 armed timers,
  where the walk added 37 to 93 us to the median); the walk change took the
  `none` floor at 1024 timers from 57 to 35 us, `spin cpu2` at 1024 from about
  312 or 207 us to 35 us, and the `early boot` runs above 250 us from 48 of 168
  (both changes reverted) to 3.
- Five of the 336 `none` runs of the two builds read a p99 of 0.53 to 14.3 ms
  (their latest wakes 2.5 to 16.2 ms late, and the catch-up wakes after a late
  one count in the p99), at 16, 128 and 1024 armed timers, with no disturber
  running. Runs like them repeated exactly on their binary and command line on
  the earlier tree, so they are schedules of the guest and not of the host, and
  they appear on every tree measured; the cause is not isolated here.
- The disturber is a worst case: tens of thousands of arm and disarm pairs in
  200 ms on one hart. A system that arms timers at a realistic rate holds the
  lock for a small fraction of that.

### Does it exceed the interrupt-off budget?

No absolute interrupt-off budget is asserted in this file: the hardware figure
waits for the FU740 run (`scripts/fu740-irqoff-budget.sh`). Against the
100 us the file uses for one kernel entry's bounded work (`XFER_BUDGET_US`, and
the 102.8 us pte-span ceiling) and the 250 us timer-expiry reference:

- The scan does not exceed it. It reads the head of each of the four slots, 89
  instructions at any armed count of the measured hardware-clock timers (it also
  passes a slot's leading CLOCK_SOFTTIME timers, which the probe arms none of),
  well under 1 us on a 1.2 GHz core; the walk of every armed timer it replaced
  was 11 instructions per timer, 11,346 at 1024, an estimated 10 to 35 us. A
  wheel holds one timer for each thread blocked with a timeout and each armed
  POSIX timer, which is tens to hundreds on this system. The sorted insert still
  grows with the armed count, about 2 instructions per timer.
- The coupling through the wheel exceeds the 250 us timer-expiry reference in
  144 of 168 runs of `early cpu2` (a median of 398 us pooled over the armed
  counts) and in 37 of 168 of `late cpu2` (a median of 119 us), against a median
  of 35 us without a disturber and 57 us for the `lock cpu2` and `spin cpu2`
  controls, which exceed it in 2 runs each. It was measured only under a tight
  arm and disarm loop on a hart, on an emulator whose hart scheduling is part of
  the figure. `late boot` exceeds it once (259 us) and `early boot` never;
  `none` exceeds it in the multi-millisecond runs above.

Reading for per-hart sleep queues: the scan does not justify it. A disarm no
longer walks the wheel (the earliest deadline is read from the head of each
sorted slot), and a wheel that grows with the armed count would also remove the
insert's linear walk, all without splitting the queue. The coupling may: the
`lock` control shows that the lateness a cpu2 disturber causes goes with its
arms and disarms on the wheel and not with its kernel entries, but not that it
is contention on the wheel lock. A queue per hart, which takes the other harts'
arms and disarms off the lock and queue a hart's own timers need, and a timer
each hart programs for its own earliest deadline, which takes the clock kicks
off the boot hart, address the part that is sharing. How large that part is
stays open: a control that takes the wheel lock without changing the queue would
show only whether lock traffic alone can move the p99, not the share of it in
`late`, whose insert and unlink also set how long the lock is held. Whether that
is worth the per-hart queues and the cross-hart deadline merge depends on
whether a workload arms and disarms timers at a high rate on one hart while a
timer on another hart must meet a bound under 250 us. If it does, the rows above
are the baseline: the instruction-count rows must not grow, and the `late cpu2`
and `early cpu2` columns must approach the `lock cpu2` column.

## Binary Size Budget

`make check-size-budget` compares `riscv-none-elf-size` text, data and bss of
the kernel, roottask and `libc.so` with `docs/size-baseline.txt` and fails when
any section grows by more than its stated percentage. Sections are compared one
by one, so growth in text is not hidden by a smaller bss. A shrink past the
same percentage fails too, so the baseline is lowered and a later regression is
measured from the new floor; a smaller shrink passes with a note.

The size of `build/initramfs.cpio` has a row too, as the whole archive stays in
RAM. The build strips debug data from every ELF in it; without that step the
archive more than doubles. The limit is 5 percent, about 240 KB, since the
archive also carries the test programs, which grow with every test added.

The baseline was taken from the defconfig build with the CI-pinned xPack GCC
15.2.0. Two builds, the second a forced full rebuild (`make -Bj`), gave
byte-identical sizes, so build-to-build noise is zero and the percentage only
absorbs toolchain or configuration drift. It is 2 percent for the kernel,
roottask and `libc.so`: about 9.3 KB of kernel text, 8.7 KB of roottask text and
5.1 KB of `libc.so` text, which a feature-sized addition crosses and a rounding
change does not. The startup sources are compiled with `-Os` (`BOOT_CFLAGS`,
`mk/toolchain.mk`), except those the running kernel calls into and `arch-init.c`,
whose 128-bit shifts would need libgcc; those and the rest of the kernel are
`-O2`. The gate measures the binaries in `build/` and refuses
them when the sha256 of `.config` is not the baseline's, so a build of another
configuration is re-baselined or rebuilt, not compared. To re-baseline after an
intended change, run `make check-size-budget`, copy the sizes from
`riscv-none-elf-size` (for the archive, the bytes the gate prints) into
`docs/size-baseline.txt` in the same change, and state the reason in the commit
message. When the configuration changed, the
gate stops at the `.config` check before it compares anything: put the new
`sha256sum .config` in the `config` line and run it again to see the sizes.

The sizes are in `docs/size-baseline.txt`, the one place they are kept.

## Required Tests

Add these under `tests/userland/`:

- `rt-latency/`: high-priority periodic thread, histogram output, max jitter.
- `rt-latency/timer-jitter`: varying intervals and absolute timers.
- IRQ-to-IST trace benchmark once tracepoints exist.
- Priority-inversion regression that fails before turnstile PI/PC and passes
  after it.
- `lock-rank-stress/`: SMP sync/message/scheduler stress under
  `CONFIG_LOCK_DEBUG`.

These tests now exist in the QEMU validation flow.  Headers and sysconf may
advertise priority-inheritance and non-recursive priority-ceiling support only
while the required-pass PI/PC probes stay green.  Documentation should keep
saying "realtime goals" rather than "realtime POSIX compliant" until the
measurement provenance blocks above are current for the release being claimed.

## Capability Realtime Evidence

This table is the §7 evidence index.  A row with no measured budget is not a
release claim; it is work that must stay experimental until a probe and
provenance block exist.

| Claim area | Probe | Current evidence | Status | Owner |
| --- | --- | --- | --- | --- |
| IRQ response | trap-entry to claim/mask/record trace | instrumentation emits `irq_claim`; no measured block yet | experimental | realtime engineer |
| IST wake | trap-entry to attached IST dispatch | instrumentation emits `ist_dispatch`; no measured block yet | experimental | realtime engineer |
| Notification delivery | event/notification send to receiver wake | covered functionally by syscall tests; no latency block yet | experimental | IPC owner |
| `MsgSend` round trip | send/receive/reply benchmark | RCU endpoint-cap `MsgSend` block exists for QEMU CPUS=8 tail comparison; full same-CPU/cross-CPU budget still pending | experimental | IPC owner |
| Mutex PI/PC | `make check-rt` PI/PC probes | PI/PC probes pass under the QEMU validation flow; the `tracelogger-pi` block pairs kernel `pi_boost` events into a measured boost-to-restore span on the reference host | measured on the reference host QEMU | sync owner |
| Endpoint revoke | named endpoint detach under sender churn plus unrelated high-priority IPC | reference-host CPUS=8 `revoke-stress` blocks carry endpoint-detach and unrelated-IPC p99/max rows; reference-host CPUS=8 `syscall-testing` keeps native fault coverage green | measured on the reference host QEMU | IPC owner |
| Revoke/TLB completion | cap or mapping revoke under contention | host cap revoke tests, guest stale-map-after-`munmap()` SIGSEGV coverage, and arch TLB completion counter review exist; QEMU CI remains single-hart, so no multi-hart latency block yet | experimental | memory owner |
| Page fault | user fault to resolved mapping | no measured block yet | experimental | memory owner |
| `open()` path | path lookup plus server open | namespace round-trip block exists for QEMU throughput; not a full open latency claim | experimental | namespace owner |
| `read()` transport | existing connection read path | VFS transport tests ensure no namespace round trip; no latency block yet | experimental | I/O-service owner |
| spawn | spawn load through committed child | functional wait-handle tests exist; no latency block yet | experimental | process owner |
| RCU hot lookup paths | `rcu-lookup-measure` measurement-overhead row, cap attach/detach, endpoint-cap and raw-coid `MsgSend`, self and explicit pid connection info/flags, current-thread scheduler query, self and explicit pid scheduler-info, explicit pid/tid scheduler get, set, and get+set, self and explicit pid timer-info lookup, self and explicit pid/current-thread clock-id lookup, self and explicit pid detached thread-create return, self and explicit pid detached thread-create child-start observed, self and explicit pid joinable thread-create+join, and self and explicit pid post-child-store join path | reference-host CPUS=8 current RCU-sched blocks and old-SMR baseline logs now exist for the measured rows; RCU has mixed p99 results and noisy max tails, so full RCU-over-SMR latency superiority remains open | measured on the reference host QEMU; optimization open | kernel owner |
| LKL domains | user-mode `lkl-fsd`/`lkl-netd` only | `lkl-gate` proves absent-domain `/fs/root` and `/net` denial in `make check-rt`; `lkl-fsd-tree`, `lkl-netd-http`, and `lkl-netd-revoke` drive the current I/O-service interfaces through guest tools and measured `lkl-measure` rows above | experimental; measured but not yet within budget | driver reviewer |
| Thread lifecycle | thread create, join, cancel, and exit under the `syscall-testing` thread suite | covered functionally by the `syscall-testing` thread and sync suites; no latency block yet | experimental | process owner |
| Scheduling order | fixed-priority and round-robin dispatch order under contention | `--mode rr-fairness` and `--mode sporadic-budget` check ordering and budget behavior on the named QEMU configuration; no hardware timing claim | experimental | realtime engineer |
| Capability denial | withheld-capability and stale-handle requests return the documented error | `tests/userland/capgate.c` and `make check-cap-namespace` check denial functionally; no denial-latency block yet | experimental | IPC owner |
| Timer expiry | timer expiry delivery and tickless idle wake | `tests/userland/timers.c` and `--mode tickless-idle` check expiry and idle behavior functionally; the timer-jitter block above is the only measured timer row | experimental | realtime engineer |
| Fault recovery | user fault, malformed capability, and illegal private call handled without widening authority | `--mode fault-recovery` smoke-tests four fault classes; `--mode rt-abuse` faults and restarts a server under load while a periodic task's lateness stays within its QEMU functional budget (the abuse blocks above); no recovery-latency block yet | experimental | memory owner |

### Sporadic replenishment under concurrency

After its budget-drop phase, the sporadic-budget probe runs six sporadic
threads on harts 1 to 3 (budget 2 ms, period 10 ms) that burn 1 ms or more
between blocks, so each exhausts, blocks and is replenished all the time,
while a churn thread flips the policy of two more such threads and starts and
joins short-lived sporadic threads for three seconds. One of the six seen at its
low priority for more than one second counts as stuck; the two others do not
count, since setting a thread's policy puts a lost replenishment right.
With the lock taken out of the replenishment functions the kernel crashes in the
cleanup check in each of three boots. The hold of `ss_repl_slock` is one walk of
a list with an entry per sporadic thread; it is not timed. Interrupts also stay
off through the priority change that restores a dropped thread: one
`thread_prio_update_dpp`, whose priority-inheritance chain walk is bounded by
the chain depth.

Measured in this mode on four harts under QEMU on a loaded host (10 MHz
timebase, so 0.1 us steps, in power-of-two buckets; a maximum includes time the
host took the vCPU away): a drop that a tick finds due used to keep interrupts
off from the look at the budget to the end of its priority change, for less than
51 to 102 us in the median and for at most 1.7 ms in the median boot. The charge
and the priority change are now two sections with interrupts on between them.
The first, the hold of `ss_repl_slock`, takes less than 3 to 6 us in the median
and at most 0.4 ms in the median boot (timed before the kick of the boot hart's
clock was put back in it). The second, the hold of `sync_pi_slock` over the
change, was not timed by itself. A restore is unchanged: less than 26 to 51 us in the median
and 1.6 to 1.8 ms at most in the median boot.

A priority change reads the thread's queue again once it has that queue's lock
and tries again if a wakeup or a steal moved the thread (`thread_lock_dispatch`).
A try is one dispatch lock and follows a wakeup or steal of that thread made
since the last one, so their number is bounded by how often other harts can move it
meanwhile. A caller with interrupts off keeps them off over the tries. In 60
boots of this mode with the change held before the lock for 200 us and each
wakeup before its link for 2 ms, four changes tried again, once each.

On an idle system no hart runs the resched that makes a due replenishment, so
the boot hart, whose idle timer is armed for the earliest due time, makes it in
its idle loop on SMP, with interrupts on between two of them. A pass makes every
due one, at most one per sporadic thread, and a timer that comes due meanwhile
waits for its end. Without that an entry waited for the next thread to run: one
due at 1,450 ms was applied at 1,696 ms in a diagnostic boot.

## Runtime Footprint Gate

Run `make footprint-report` before landing §7 patches that add resident tables,
caches, servers, or always-on fast paths.  The report emits CSV rows for the
kernel, roottask, libc/ldso, always-on servers, `initramfs.cpio`, and every file
installed into the initramfs archive.  It also emits `surface` rows for every
non-spare public kcall slot and every private roottask kcall, plus
`surface-total` rows for each namespace.

For before/after review, save a baseline before the patch and pass it back as
`FOOTPRINT_BASE` after the patch:

```
make -s footprint-report > /tmp/rtmux-footprint-before.csv
FOOTPRINT_BASE=/tmp/rtmux-footprint-before.csv make -s footprint-report
```

The delta parser ignores any build progress printed before the `kind,path,...`
CSV header.  The second report includes `delta` rows for changed
text/data/bss/total/bytes columns, including syscall/private-kcall count changes
and initramfs growth.

§11 LKL prototypes have an 8 MiB resident-size ceiling per server before
imported Linux heap pages.  The build-only `lkl-fsd` and `lkl-netd` rows are
included when present.  They are not built by the default `make`; build them
explicitly with `make lkl-servers`, after which `make initramfs` copies whichever
binaries exist into `initramfs.cpio`.  `make footprint-report` fails if either
LKL server's text/data/bss total exceeds the 8 MiB ceiling and emits an
`lkl-heap` row for each built server's configured `mem=` ceiling.

With the per-personality archives and `mem=16M`, `docs/lkl-domain.md` records
the current accounted pair: `lkl-fsd` at ~35.4 MiB (5.16 MiB text/data/bss,
16 MiB LKL page allocation, ~14.25 MiB reserved stacks) and `lkl-netd` at
~34.3 MiB (5.56 MiB text/data/bss, 16 MiB LKL page allocation, ~12.75 MiB
reserved stacks), ~69.7 MiB together.  Node1 CPUS=8 re-validation passed
`lkl-fsd-tree`, `lkl-netd-http`, `lkl-multi`, `lkl-multi --stress`, and
`lkl-netd-revoke` ×20 at `mem=16M`, cutting the page-allocation floor from
48 MiB to 32 MiB across the two domains.  The served `/stats` and `/net/stats`
files remain the live source for `page_current`, `dma_*`, net bounce-copy bytes,
LKL block-copy bytes, thread count, and stack-reservation figures; `make
footprint-report` intentionally stays a build/report gate and does not boot QEMU
to scrape those diagnostics.

Review rule: each resident growth must name the reason, ceiling, and expected
latency or diagnosability benefit.  Reject permanent caches or duplicate tables
that optimize uncommon paths without a measured win.

## Lock/IPI Replacement Gate

Do not replace existing lock, scheduler, or IPI paths with server messages until
the current path has a measured budget block and the proposed message path has a
strictly better bound or removes a proven correctness hazard.

| Remote operation | Current path | Replacement status | Required evidence before conversion |
| --- | --- | --- | --- |
| reschedule request | scheduler state plus `IPI_RESCHED` | no replacement planned | before/after wake latency and jitter |
| TLB shootdown | PTE publish plus `IPI_TLB_FLUSH` / arch completion counter | no replacement planned | stale-map test plus measured multi-hart ack latency budget |
| timer reload | timer state plus `IPI_CLOCK_LOAD` | no replacement planned | timer jitter before/after |
| endpoint wake | channel/connect queues plus scheduler ready path | no replacement planned | `MsgSend` round-trip and high-priority interference budget |
| namespace open | servers/roottask/path lookup and target I/O-service message | no replacement planned until namesrv exists | path lookup/open latency and namespace race tests |

## Fast-Path Candidate Gate

Fast paths are disabled by default unless they preserve rights checks and win a
measured budget.  Non-winning code must be deleted or kept out of the build.

| Candidate | Invalidated by | Evidence needed |
| --- | --- | --- |
| same-CPU `MsgSend` handoff | endpoint generation or receiver state change | send/receive/reply before/after latency |
| short in-register payload | ABI version and endpoint rights | payload-size histogram plus latency win |
| scheduling-context donation | priority/runmask change | PI/PC and message jitter before/after |
| endpoint rights check cache | cap generation change or revoke | cap lookup latency and revoke contention |
| namespace prefix cache | namespace version or entry generation | `open()` latency and stale-entry race tests |
| fixed-size cap-transfer metadata | cap generation change or receiver quota | transfer/revoke latency and footprint rows |

## Realtime Partitioning Judgement

Do not add a Linux-cgroup-shaped realtime hierarchy yet.  Current evidence is
enough for fixed-priority experiments, not for another scheduler/accounting
layer:

| Need | Current RTMux mechanism | Evidence | Judgement |
| --- | --- | --- | --- |
| CPU placement | thread runmask and inherited runmask; ISTs pin to owner hart | `pi-inversion-xfail` and `rt-latency` run under `make check-rt` | keep using explicit affinity |
| IRQ steering | IRQ attach records owner hart and pins IST delivery | IRQ contract documents trap-to-IST rules; trace latency remains a required gap | no hierarchy until IRQ latency blocks exist |
| Memory/accounting | path object accounting and rlimit scaffolding | `docs/ioserv-accounting-design.md`; `/sys/ioserv-accounting` is object-count only | do not turn counts into reclaim policy |
| Capability quotas | endpoint rights and cap-table tests | host cap tests cover stale, malformed, pinned-revoke, and contention cases | quotas need measured lookup/revoke costs first |

The next partitioning step, if evidence demands one, should be a flat
capability quota on an existing process or server boundary with a named latency
budget.  Avoid nested cgroup-style hierarchy until a measured workload shows
that runmask, IRQ affinity, and existing process/I/O-service boundaries cannot
isolate it.


### Spinlock admission

For an IRQ-off kernel lock, each other hart can hold or wait for at most
one ticket. A new waiter therefore waits for at most (online CPUs minus
one) critical sections. Holder duration and host vCPU scheduling determine elapsed
time. The 16-bit ticket space covers the configured maximum of 64 harts.
Capability operations run with their incoming interrupt state, so an
interrupt or preemption can extend a queued capability operation. Console
crash takeover uses a separate test-and-set lock.

The eight-hart lock-debug fixture first queues every worker behind one owner,
then checks 80,000 grants in ticket order across the 16-bit wrap. It uses the
same lock observation as the monitor to check the released state. The longest acquisition took 71.86 ms and 154.50 ms in two
eight-hart parallel TCG runs.

Three paired four-hart instruction-clock TCG runs passed `rt-check`.
FIFO wake p99 was 20.5, 17.1 and 31.3 µs with test-and-set and 17.2,
17.2 and 20.6 µs with tickets. In a separate `mutex-uncontended` run
the default lock/unlock p99 was 210 ns for both builds. The ceiling
mutex measured 9.4 and 9.5 µs respectively. These measurements use
`-icount shift=1,sleep=off -accel tcg,thread=single`.


### Priority inheritance during mutex acquisition

A contending thread lends its effective priority before joining the mutex
wait queue. During that interval, raising or lowering its priority refreshes
the turnstile maximum. If a waiter takes the free mutex, it inherits the
remaining contenders' maximum. If a third thread took the mutex during the
priority walk, the waiter updates that owner's loan after releasing the
chain lock.

The four-hart `--mutex-handoff-loan` fixture holds a waiter at each of
these transitions. Its observer starts before contention and stays alive
until it releases the stall. Separate injected faults cover wait-bit
withdrawal and turnstile allocation failure.

### Sync wait and exit path cost

`syscall_testing --sync-path-cost` times three kernel paths on one hart under
`-icount shift=1,sleep=off -accel tcg,thread=single`, where the monotonic
clock advances 2 ns per guest instruction and host load does not enter the
result. Each kernel ran the same test binary twice in one boot; the two passes
are shown where they differ. Values are ns per operation.

| Kernel | thread create+join | semaphore handoff round | raw mutex lock+unlock |
| --- | --- | --- | --- |
| build 12 (before) | 2920253 / 2924539 | 11143 / 11134 | 3538 |
| build 13 (exit skips the chain scan) | 2890242 / 2894466 | 11135 / 11126 | 3538 |
| build 14 (one SCHED lock per untimed block) | 2891301 / 2894467 | 10969 / 10977 | 3538 |
| one probe per sync call | 2890344 / 2894316 | 10316 / 10315 | 3208 |
| no PI lock for unbound waiters | 2890242 / 2894425 | 10168 / 10159 | 3208 |

Read as instructions: an exiting thread that never owned kernel-visible sync
state saves about 15000 (the 128 chain locks it no longer takes); a blocking
wait saves about 40 (one SCHED lock round trip); each sync kernel call saves
about 82 (the second fault-armed probe); each wake of a waiter bound to no
turnstile saves about 38 (one `sync_pi_slock` round trip). The create+join
figure is not dominated by the RCU grace period the reap waits for, so its 1%
is not an understatement from that wait (see "Where create+join time goes"
below).

#### Where create+join time goes

Reap's grace period (`rcu_sched_try_synchronize` with `THREAD_REAP_WAIT_NS`)
was suspected of the 2.9 ms. Two measurements show it is not. First, with the
`--sync-path-cost` command above, the same kernel was run with that wait
skipped (an experiment only; it is unsafe) and unmodified, on the instruction
clock, on the current base, which includes the later dispatch changes, so
its kept-wait figures differ from the earlier tables by about 5%. Thread
create+join, ns per operation:

| Harts | Wait kept | Wait skipped |
| --- | --- | --- |
| 1 | 2745878 | 2745566 |
| 4 | 2881328 | 2918796 |

At one hart the two differ by 0.01%. At four the skipped run is not faster, so
the difference is run-to-run noise. A hart that is idle or in user mode is
quiescent, so the grace period finds no reader to wait for.

Second, `--mode rcu-lookup-measure` (wall clock, `thread-join-post-store-self`,
1000 destroys) splits the instrumented destroy. Per destroy:

| Phase | 1 hart | 4 harts |
| --- | --- | --- |
| RCU grace period | 3.1 us | 7.1 us (0.9 us waited, 13 of 1000 destroys) |
| pin drain | 2.2 us | 3.7 us (none waited) |
| active-hart scan | 0.6 us | 1.1 us |
| object free | 23.8 us | 41.5 us |
| join wake to notify (post-ready) | 33.7 us | not split |

The instrumented destroy phases above are tens of microseconds, against a
create+join p50 of about 4.9 ms (1 hart) and 6.6 ms (4 harts) on that wall
clock. They omit the release of the thread's stack, which is not small: see
"Where create+join time goes, by phase" below, which times it and the stack
map, and shows that neither the destroy nor the thread creation proper is the
cost: the stack map inside pthread_create and its unmap in join are.
Removing or batching the reap wait would change create+join by well under 1%,
so no wait was removed.

The rows above were measured before the series was rebased onto build 15,
which added the K65a dispatch changes. Measured again on that base, with one
test binary under three kernels:

| Kernel | thread create+join | semaphore handoff round | raw mutex lock+unlock |
| --- | --- | --- | --- |
| build 15 (before) | 2999908 / 3001132 | 11346 / 11347 | 3643 / 3640 |
| this series without the PI lock change | 2999453 / 3001089 | 10693 / 10693 | 3309 / 3309 |
| this series | 2999458 / 3001089 | 10537 / 10546 | 3309 / 3309 |

The savings match in instructions: about 83 per sync call (167 per lock and
unlock pair) for the probe, and about 78 per handoff round (two wakes) for the
PI lock.

```perf-evidence
claim: a sync kernel call arms one fault-safe probe instead of two, and a wake, timeout or signal of a waiter bound to no PI turnstile no longer takes sync_pi_slock
metric: instruction-clock time per operation of syscall_testing --sync-path-cost (2 ns per guest instruction): raw mutex lock+unlock (two sync calls), semaphore handoff round (four sync calls, two wakes)
command: EMU_QEMU_OPTS="-icount shift=1,sleep=off -accel tcg,thread=single" CPUS=1 scripts/qemu-regress.sh --mode syscall-testing, on an image whose init runs syscall_testing --sync-path-cost twice
config: local host (48 cores, saturated by other guests; the instruction clock keeps host load out of the figures), CPUS=1, QEMU 11 TCG virt, bundled OpenSBI, one test binary under each kernel
baseline: build 15: raw mutex 3643 and 3640 ns, semaphore handoff 11346 and 11347 ns per round
result: without the PI lock change: raw mutex 3309 ns, semaphore handoff 10693 ns; with it: raw mutex 3309 ns, semaphore handoff 10537 and 10546 ns
rollback-threshold: a raw mutex figure at or above the baseline 3640 ns, or a semaphore handoff figure at or above 11250 ns, on the same instruction-clock run withdraws the claim
```

The lock windows these paths keep are in `scripts/preempt-inventory.txt`
(`kernel/sync/wait.c`); the PI loan update bound, 512 list steps under
`sync_pi_slock`, is derived in `docs/pi-pc-design.md` "Exit Paths".

#### Where create+join time goes, by phase

The tables of this subsection down to "Batching the page-quantum calls" are
the profile before roottask read quanta in ranges; that subsection gives the
figures after.

`syscall_testing --create-phase` splits a create+join into the call that
creates (`create`: `pthread_create` to its return) and the call that joins
(`join`). It runs each on the default stack, which the kernel has roottask map
and later unmap, and on a stack the caller supplies, which takes neither. The
difference is the stack's map and unmap. One hart on the instruction clock
(`EMU_ICOUNT=1`, QEMU 11, where `rdinstret` counts instructions; the same run
on QEMU 8.2.2 gives exactly twice the figures in nanoseconds) and instructions
per operation, mean of 200, three passes agreeing to within 0.01%:

| Phase | Instructions | Share |
| --- | --- | --- |
| Stack map, roottask MAP (in `create`) | 985700 | 71.4% |
| Stack unmap, roottask UNMAP (in `join`) | 383400 | 27.8% |
| Everything else (create, first schedule, TLS, exit, join) | 11500 | 0.8% |
| Create+join, default stack | 1380600 | 100% |

The last row is 2.76 ms at the clock's 2 ns per instruction, the figure of the
tables above. The remainder is a create of 6400 and a join of 5000
instructions on the caller's stack. Throwaway `rdinstret` stamps in
`thread_create` and `thread_specret` (not in the tree) split the kernel part
of one create, in instructions:

| Kernel phase | Instructions |
| --- | --- |
| System call entry to `thread_create` | 237 |
| `thread_create` to the switch to the new thread | 1882 |
| First schedule: switch to `thread_specret` | 711 |
| `thread_specret` once the stack is in place | 138 |
| TLS setup (`memset` of the TLS block and its fields) | 148 |
| Waking the creator, and the end of `thread_specret` | 441 |
| Stack request: checks, park, notify roottask | 1330 |
| Roottask MAP, notice to the thread's resumption | 992952 |

The first six rows add to 3600 and the rest of the 11500 is the trap in and
out, the new thread's exit and the join. The stack rows are the default stack
only. On a caller-supplied stack the kernel create path is under 4000
instructions, 0.3% of the default total.

A flat profile of 1500 default create+joins (QEMU 11 `hotblocks` plugin,
boot subtracted, 1364000 instructions per operation) shows where roottask's
MAP and UNMAP spend it. Roottask cannot read the kernel's page-quantum array,
so each field it reads or writes is a privileged call (`PA_PQ_OP`), and it
cannot write the kernel direct map, so zeroing is a kernel call too:

| Where | Instructions | Share |
| --- | --- | --- |
| Trap entry and return, per `PA_PQ_OP` call (about 1660 calls) | 890000 | 65% |
| Kernel `memset` (8-byte stores, about the stack's size in bytes) | 265000 | 19% |
| `kext_pa_pq_op` itself | 89000 | 7% |
| Roottask user code | 43000 | 3% |

The same pair on a bare region, from `--create-phase` (instructions per
call, one store to the top page between them at 17):

| Region | MAP | UNMAP |
| --- | --- | --- |
| 4 KiB | 194790 | 129860 |
| 16 KiB | 213371 | 135887 |
| 64 KiB | 287711 | 159780 |
| 256 KiB | 585796 | 255411 |
| 1 MiB | 1780686 | 638854 |

A MAP is about 189000 plus 6200 per page, an UNMAP about 128000 plus 2000 per
page. A stack of 512 KiB and a guard page is 129 pages: 990000 and 385000, as
measured. The per-call part is a quarter of the pair and the per-page part
three quarters.

The same split on the wall clock, mean of three passes on a host running other
work, so the nanoseconds move from run to run:

| Harts | Default create | Default join | Caller's stack create | Caller's stack join |
| --- | --- | --- | --- | --- |
| 1 | 2.88 ms | 1.33 ms | 25 us | 14 us |
| 4 | 4.95 ms | 2.43 ms | 43 to 79 us | 17 to 31 us |

Each nanosecond figure holds one clock read (2 us on the instruction clock). `rcu-lookup-measure`
on the same host reads p50 3.62 ms (1 hart) and 7.11 ms (4 harts) for
`thread-create-join-self`, 3.58 ms and 6.96 ms for `thread-create-return-self`,
and 1.15 ms and 2.26 ms for `thread-join-post-store-self`: the join row is the
stack's unmap, not the destroy. At four harts every phase is slower on the wall
clock, and the stack map is still 98% of a create.

Without a kept stack (the last subsection of this profile) the dominant phase is therefore
roottask's MAP of the thread's stack, 71% of a create+join, and with its UNMAP 99%. Thread creation proper (kernel
`thread_create`, TLS, first schedule) is about 3600 instructions. This is not a
QEMU or host artefact: the instruction clock counts guest instructions, the
count differs between QEMU 8.2.2 and 11 (8.2.2 reads about twice per
instruction, see the config line below), and no idle time is in it (the
instruction and nanosecond figures differ by exactly the clock's factor of
two). The milliseconds are scaled by the translator's speed, which is slower on
trap-heavy code than silicon would be, but the 1660 privileged calls and the
512 KiB of zeroing are the guest's own work. Earlier text here that put the
cost in creation as opposed to teardown was half right: the thread's own create
and destroy are each under 1%, and the stack's map (create side) and unmap
(join side) are the cost.

#### Batching the page-quantum calls

Roottask cannot read the kernel's page-quantum array, and the profile above
shows what that cost: about 1660 `PA_PQ_OP` calls per create+join, one for
each field it read or wrote, six or more for every page of a map and four for
every page of an unmap, plus a pass down the object's chain for each of the
phases of a map. Three changes cut them, none of which gives roottask more of
the array than it had:

- Two range ops of `PA_PQ_OP`, `PA_PQ_GET_FLAGS_RANGE` (the flags of up to 256
  consecutive quanta into a roottask array) and `PA_PQ_MODIFY_FLAGS_RANGE` (on
  each of up to 256 quanta whose flags match a test, one read-modify-write of
  the flags, with the count changed in the result). A map or an unmap reads a
  window of flags once, decides from it as the single reads did, and marks each
  stretch of pages it passes with one call. A modify may also give the flags
  from before the change, for up to 128 quanta
  (`PA_PQ_RANGE_BOTH_MAX`), so a walk that marks every page it reads makes one
  call for both.
- `PA_PQ_GET_NODE`, which gives flags, `blk`, `run`, `qpos` and `next` of one
  quantum in one call. A walk of an object's chain (insert, walk, delete)
  asked for three to six of them for each node. `PA_PQ_SET_INUSE_QPOS` gives
  them too, as they were, and links the last run of a chain to the one after
  it: an insert makes one call for each new run.
- The one-quantum ops are unchanged, and roottask goes back to them when a
  range is refused, which is what a fake quantum (one in roottask's own heap)
  gets.

The range ops take only quanta of the kernel's array, checked as a whole
before the first is read or written: a count of 0 or above
`PA_PQ_RANGE_MAX`, a start that is not on a quantum boundary of the array, and
a run that ends past its end (no sum of start and count is formed, so a huge
count cannot wrap) fail with `EINVAL` and change nothing. The destination of a
read is checked as a user slice (`EFAULT`, with nothing written, when its first
or last byte is not writable). A range call is a fixed cost of about 1570
instructions (trap entry and exit, dispatch) and at most about 18 for each
further quantum, measured with `rdinstret` around the call on one hart of
QEMU 8.2.2, whose count is about twice QEMU 11's: 1572 for one quantum of a
modify, 6162 for a modify of 256, the cap, and 5776 for a read of 256. The
built loop is about 10 instructions a quantum. A modify that also gives the
flags is 6490 for 128, its cap. With interrupts off that is
at most about 6500 instructions for either op. It is an instruction count on an emulator, not a time on
hardware, so no claim is made against the 100 us budget; a longer run is
several calls.

The same one-hart instruction-clock run, QEMU 11, mean of 200, three passes
agreeing to 0.02%, before and after (instructions per operation):

| Phase | Before | After |
| --- | --- | --- |
| Stack map, roottask MAP (in `create`) | 985700 | 331400 |
| Stack unmap, roottask UNMAP (in `join`) | 383400 | 87800 |
| Everything else (create, first schedule, TLS, exit, join) | 12500 | 12500 |
| Create+join, default stack | 1381600 | 431700 |

The before column is a second run of the tree of the first table, which has
1380600 and 11500 elsewhere: 1000 apart in 1.4 million.

| Region | MAP before | MAP after | UNMAP before | UNMAP after |
| --- | --- | --- | --- | --- |
| 4 KiB | 194909 | 105133 | 129826 | 73197 |
| 16 KiB | 213564 | 110506 | 135860 | 73616 |
| 64 KiB | 287895 | 131348 | 159733 | 74924 |
| 256 KiB | 585909 | 216103 | 255403 | 80453 |
| 1 MiB | 1780578 | 556367 | 638837 | 102155 |

A MAP is now about 103000 plus 1770 per page (6220 before), an UNMAP about
73000 plus 114 per page (1996 before). What is left of the per-page cost of a
map is the kernel's zeroing of the page, and the fixed part is the rest of the
privileged calls of a map and an unmap (the allocation, the chain, the
page-table work), not touched here. The caller's-stack rows (6447 and 6008) did
not move, as they take neither path.

```perf-evidence
claim: roottask reads and marks the quanta of a map or unmap a range at a time, and walks an object's chain a node at a call
metric: instructions per operation of syscall_testing --create-phase: pthread_create plus pthread_join on the default stack, and mmap plus munmap by size
command: EMU_ICOUNT=1 CPUS=1 scripts/emu.sh, log in and run syscall_testing --create-phase (interactive, no automated mode), tree before and after the change
config: RV64 QEMU 11 virt, 1 hart, 256 MiB, single-thread TCG icount shift=1 sleep=off, bundled OpenSBI, defconfig, xPack GCC; on QEMU 8.2.2, where rdinstret counts differently, create+join is 864000 after and 2765000 before
baseline: create+join 1381600, region MAP 189000 + 6220 per page, UNMAP 128000 + 1996 per page
result: create+join 431700 (3.2 times fewer), region MAP 103000 + 1770 per page, UNMAP 73000 + 114 per page
rollback-threshold: a create+join above 700000 instructions, or a per-page UNMAP above 1000, on the same run withdraws the claim
```

#### Default stacks kept for reuse

The two phases above are one map and one unmap of the same 129 pages for every
thread, so roottask now keeps a thread's default stack when the thread exits and
hands it to the process's next default-stack create (`servers/roottask/mem/as/
stkcache.c`, called from `proc_stack`). The kernel is unchanged: it still asks
roottask to map and to unmap, and roottask answers the unmap by keeping the
mapping and the map by returning a kept one.

What is kept, and for whom:

- Per process, in a record found by the process's full pid, so a stack is only
  ever reused by the process that held it. The records are a pool of 64
  (`ROOT_STACK_CACHE_PROCS`), not a field of the 4096 process slots: roottask's
  image is carved from the kernel heap, and a per-slot cache cost it 192 KiB,
  which was enough to make `nfds race` and `spawn_concurrent` run out of kernel
  memory in the full suite. A process that finds the pool full maps and unmaps
  as before. The record is cleared with the address space, at exit and at
  exec, and a range that is already in the record is not kept twice.
- Only a stack of `DEF_VIRTUAL_THREAD_STACKSIZE` (512 KiB) plus its guard, and
  only one that the address-space map still shows as it was made: a guard entry
  (flags exactly `MAP_STACK`, no backing) leading writable anonymous `MAP_STACK`
  entries. The same read-back runs when a stack is taken, so a range the process
  unmapped or remapped since is dropped and a new stack is mapped. A kept
  stack's map entries also carry a mark (`EXTRA_FLAG_STACK_KEPT`) that a take
  requires: a mapping the process makes over the range, with `MAP_FIXED` and
  the very shape of the stack, has entries of its own without it, and is never
  handed to a thread. A reused
  stack therefore has the guard it was made with, and the guard is never unmapped
  while the stack is kept.
- At most `ROOT_STACK_CACHE_MAX` = 2 stacks per process, the first two to be
  given back. Two cover a create+join loop (one) and a pair of workers that are
  joined and recreated (two). A process that creates more threads at once maps
  the rest and unmaps them at exit as before. The address space a process holds for
  the cache is at most 2 x (512 KiB + 4 KiB guard) = 1032 KiB, once it has
  created a thread. Of that, 1024 KiB is backed memory and counts against
  `RLIMIT_DATA`; the guard pages have no backing, and all of it counts against
  `RLIMIT_AS`. A guard larger than one page is not kept. No process holds more,
  whatever its history, and the system as a whole holds at most 64 x 1032 KiB =
  64.5 MiB.
- Access is under the process's address-space write lock, which already
  serializes the `proc_stack` requests of one process, and the pool has a mutex of
  its own, a leaf taken for a few loads and stores and never across another lock
  or a mapping call. A stack leaves the cache
  before its thread is told of it and enters it only for a thread parked in
  `STATE_STACK`, which runs no user code on it, so a live thread never has a
  kept stack and two threads never have one. No kernel lock, rank or
  interrupt-off window is involved. A concurrent create and exit in one process
  queue on the address-space lock as they did for the map and unmap.
- Not zeroed. A new stack is zero from the allocator; a reused one holds the
  previous thread's frames. The stack only returns to the process that wrote it,
  so no data crosses a process boundary, and POSIX does not give a thread a
  zeroed stack.
  Zeroing would cost the 265000 instructions the profile above attributes to
  `memset`, most of the map that remains after the range ops.
- Released under pressure. RTMux does not reclaim memory a process uses
  (`docs/oom-admission-policy.md`); a kept stack is memory it does not. A
  mapping that the process's `RLIMIT_AS` or `RLIMIT_DATA` limit refuses unmaps
  the process's own kept stacks, the only ones those limits count, and tries
  once more (`as_mmap`). Any other `ENOMEM` of a mapping (physical memory or
  address space run out), and the backing of a shared-memory object that finds
  no physical memory (`reserve_pages`, under `F_ALLOCSP`, a growing write to
  `/dev/shmem`, `shm_ctl` and an anonymous shared mapping), unmaps the kept
  stacks of every process and tries once more (`as_stack_cache_reclaim`). The
  backing of an anonymous shared mapping is made under the address-space lock
  of the process it maps into, which that reclaim only tries, so when the
  backing finds no memory `vm_map` unmaps that process's own kept stacks
  itself and creates the object once more. An
  `ENOMEM` that
  no memory would answer (a size that overflows, an address space being torn
  down, a failure injected for a test, a tail mapping that had its own retry)
  is not retried. The requester's
  own are unmapped under the address-space lock it holds; another process's
  under its address-space write lock, taken only if it is free
  (`proc_trywlock_adp`). Waiting for it could deadlock: the requester holds a
  lock of its own, and a request holding the other's lock may wait for it
  (exec takes the image's lock, then the new address space's). A process found
  busy keeps its stacks for that attempt. Under the other's lock the record is
  read again and the slot must still carry its pid, and each range is read back
  from that address space before it is unmapped, as on a take, so a record
  never names a range of another owner. The private copy of a read-only private
  mapping made at its first write (`EXTRA_FLAG_COW_LAZY`) runs in the fault
  path with more locks held and is not retried. The kernel's
  `kext_stack_purge`, which reclaims the roottask pool's own stacks, has no
  caller and cannot reach roottask's per-process state (it is not a global
  purger, see `thread_init`), so it is not used.
- The bound is unchanged. With the release above, a kept stack is memory that
  a mapping or a shared-memory growth which would fail for want of memory can
  have, so a lower cap would buy those no memory, and would cost the map for a
  pair of workers. Other allocations do not take it: the kernel heap, roottask's
  own heap, and the first-write copy above. Kept stacks stay mapped, so they
  already count against the holder's limits: the 1024 KiB of backed stack
  against `RLIMIT_DATA`, that and the two unbacked guard pages, 1032 KiB,
  against `RLIMIT_AS`. Only the backed part takes physical memory. The most the
  system holds is still 64 x 1032 KiB = 64.5 MiB of address space, 64 MiB of
  it backed; before this release all of it could make another process's
  mapping fail, now none of it can but that of a process whose address space
  is busy at that moment.

`syscall_testing --create-phase`, one hart, instruction clock, mean of 200 and
three passes agreeing to 0.2%. Before is the tree with the range ops above,
after adds the kept stacks. The harness here is QEMU 8.2.2, whose
`rdinstret` reads twice the instruction count of the QEMU 11 figures above
(create+join was 874600 on it before, against 431700 on QEMU 11 for the range
ops; the two harnesses differ by 1.3% after halving). The table gives QEMU 11
units, the measured figure halved:

| Phase | Before | After |
| --- | --- | --- |
| `pthread_create`, default stack | 341300 | 21200 |
| `pthread_join`, default stack | 96000 | 21600 |
| Create+join, default stack | 437300 | 42800 |
| Create+join, caller's stack (for comparison) | 12500 | 12500 |

Create+join falls to 9.8% of what it was, a factor of 10 (a factor of 32 from
the 1380600 before the range ops). The 30000 above the caller's-stack pair
is the two requests to roottask (notification, the address-space lock, the map
read-back, resuming the thread) that stay. No wall-clock figure at four harts
is given for the combination: the instruction clock is the measure here.

```perf-evidence
claim: a thread created with the default stack takes a stack kept by an earlier thread of the process instead of a new mapping from roottask, and a thread that exits keeps its stack for the next
metric: retired-instruction-clock cost of pthread_create plus pthread_join with the default stack, from syscall_testing --create-phase, in QEMU 11 units (QEMU 8.2.2 reads twice that)
command: EMU_ICOUNT=1 CPUS=1 scripts/qemu-regress.sh --mode icount-gate, on an image whose init runs syscall_testing --create-phase in place of the gate
config: QEMU 8.2.2 TCG virt, one hart, instruction-count clock, mean of 200 operations, three passes, tree with the page-quantum range ops
baseline: 437300 instructions (create 341300, join 96000)
result: 42800 instructions (create 21200, join 21600)
rollback-threshold: a create+join at or above 200000 instructions on the same run withdraws the claim
```

The first create in a process, and each create beyond the two kept stacks,
still pays the map: about 335000 instructions. The tests are `syscall_testing
--stack-cache` (reuse, the bound, distinct live stacks, the guard of a reused
stack, concurrent create and join, the `RLIMIT_AS` release, the cache freed
with its process, and the release to another process) and the stack-overflow
fault children, whose overflowing worker now runs on a reused stack. For the
release to another process a child keeps two stacks while the suite fills
physical memory, then a 768 KiB mapping, and a 768 KiB growth of a
shared-memory object, must succeed and leave the child with none kept and a
next thread on a new stack; without the release both fail with `ENOMEM`. So
must a 768 KiB anonymous shared mapping the child makes itself, whose backing
only its own kept stacks can give; without `vm_map` unmapping them it fails.
One past the 16 TiB an object can index must fail and leave the child's two
kept stacks alone. A
last case maps and unmaps with the memory nearly full while a child creates and
joins threads from four workers, so that the release runs between a stack being
kept and taken; a create refused meanwhile is tried again, and every one of
the 600 must make its thread.

The release adds nothing to a create or a join that finds a kept stack: it
runs only after an allocation has failed. The mark of a kept stack's map
entries is set by the put and cleared by the take, on the stack's two entries.
`--create-phase` on the same harness, in QEMU 8.2.2 units (QEMU 11 reads half):

| Default stack | `pthread_create` | `pthread_join` |
| --- | --- | --- |
| Before | 42320 | 41320 |
| With the release | 42320 | 41320 |
| With the release and the mark | 42380 | 41372 |

The mark costs 112 instructions a create+join (56 in QEMU 11 units, 0.13%); the
caller's-stack pair reads create 12885 and join 10070 in all three.

### Timer vector scan on thread exit

`syscall_testing --timer-exit-scan` joins 100 workers in each of three
conditions. The first group exits before the process creates any timers. For
the other groups the main thread creates 48 timers, retains every fourth
timer, and arms all 12 for one hour. Workers in the last group rearm one of
those timers on themselves before exiting. Each group checks that all the
retained timers are still armed.

The measurement starts after the exiting thread releases the process vector
lock following the heir election. It ends before the handover injection hook
and the handler drain. The probe reads guest `rdcycle`, counts visited slots
and successful holds, and prints after the second counter read. Each held
timer takes one wheel lock in the scan. On the candidate each non-final exit
also takes one wheel lock to test its target count.

| Exit condition | Vector extent | Live timers | Slots visited, baseline / candidate | Wheel locks, baseline / candidate | Baseline p99 / max cycles | Candidate p99 / max cycles |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Empty | 0 | 0 | 0 / 0 | 0 / 1 | 20 / 20 | 104 / 104 |
| All target sibling | 59 | 12 | 59 / 0 | 12 / 1 | 12014 / 12014 | 104 / 104 |
| One targets exiting worker | 59 | 12 | 59 / 59 | 12 / 13 | 12024 / 12024 | 12108 / 12108 |

The baseline column was measured on build 2, a development revision that the
published history does not hold. To repeat the measurement, use disposable
trees for the parent of the commit that skips the walk, as the baseline, and
that commit, as the candidate; the cycle counts can differ from the table's.
From each tree root, pipe the candidate's
`tests/rt-budgets/timer-exit-probe.py` output to `git apply`, then run
`make defconfig && make -j`. From the candidate tree run the following command
once per instrumented kernel with `EMU_KERNEL` set to its absolute
`build/arch/riscv/rtmux-kernel` path. Use the same candidate initramfs both
times and save each serial transcript.

```sh
CPUS=1 EMU_QEMU_OPTS='-icount shift=1,sleep=off -accel tcg,thread=single' scripts/emu.sh
```

At the guest shell run `syscall_testing --timer-target-lifecycle`, then
`syscall_testing --timer-exit-scan`. Run the probe script on the host with
`baseline <log>` or `candidate <log>` to verify the scan shapes and
report nearest-rank p99 and maximum cycles. In the lifecycle test, the worker
that disarmed, expired and deleted timers visited 8 slots on baseline and
0 on candidate. The worker leaving a periodic timer visited 8 slots on both
and its heir received the next notification.

```perf-evidence
claim: a non-final thread exit skips the process timer vector when all active timers target a sibling
metric: guest rdcycle delta for the decision and walk, 100 exits per row, including the probe's slot and hold counts
command: syscall_testing --timer-exit-scan under the timer-exit-probe.py measurement patch
config: QEMU 11.0.0 virt, bundled OpenSBI, hart 0 only, single-thread TCG icount shift=1 sleep=off, full profile, debug injection disabled, xPack GCC 15.2.0
baseline: build 2 visited 59 slots, 12014 cycles p99 in the sibling-only case
result: the candidate visited 0 slots, 104 cycles p99 in the sibling-only case
rollback-threshold: a sibling-only slot visit or a p99 at or above the baseline with the same fixture and instruction clock invalidates this claim
```

### Process exit with 16 threads

`teardown-span --teardown-span` holds 15 requests on a surviving parent's
UNBLOCK channel. The target's main thread and 14 workers each send once. The
libc listener brings the count to 16. The parent checks the count with
DEVCTL_PROC_INFO, sends SIGKILL and verifies the reap. The kernel recorded
16 active threads and 16 occupied slots at entry for every target PID.

| Kernel span | Baseline build 1 median | Candidate build 3 median | Change | Investigation threshold |
| --- | ---: | ---: | ---: | ---: |
| `exit_destroy_threads(prp, NULL)`, 16 threads, 15 reply waiters | 908.2 µs | 1133.0 µs | +24.75% | >10% |

The scratch probe reads the 10 MHz guest timebase at the process-exit call
site immediately before and after the function. All 72 targets, including
warm-ups, completed in one call. Each revision contributes 11 measured exits
from each of three fresh boots after dropping the first exit per boot. Boot
medians were 898.9, 908.3 and 945.7 µs on baseline and 1133.1, 1133.0 and
1133.0 µs on the candidate. This interval excludes spawning, signaling,
roottask retry delays, serial reporting and parent reap.

Separate attribution builds recorded 15 second-pass stamps per target on
both revisions. The explicit fallback `intrevent_flush` ran zero times on
baseline and 15 times on the candidate. Across 14 measured candidate targets
the sum of its 15 timed calls had median 0.65 µs and range
0.3–63 µs (100 ns clock resolution). The +24.75% is elapsed virtual time
for the whole revision comparison. The flush timings alone do not establish
how much a shared drain would recover. No extra IRQ load or user timers were
configured.

```perf-evidence
claim: the 16-thread process-exit median crossed the threshold for investigating drain batching on the measured RV64 guest
metric: pooled median elapsed guest time in exit_destroy_threads across 33 targets per revision
command: teardown-span --teardown-span with the disposable call-site probe on build 1 and build 3
config: QEMU 11.0.0 virt, bundled OpenSBI 1.7, 4 harts, 256 MiB, single-thread TCG icount shift=1 sleep=off, RTC clock=vm, common candidate initramfs, xPack GCC 15.2.0, full SMP config, debug injection off
baseline: 908.2 us at build 1
result: 1133.0 us at build 3 (+24.75%); raw PID-matched logs and replay kept outside the tree
rollback-threshold: investigate batching if the whole-function median grows by more than 10% under the matched settings
```

### Cost of retrying the 16-thread exit after batching

A second comparison used build 7 for both builds. The candidate also
applied the drain batching patch (SHA-256 prefix `1cd4e1daec70`). Both
kernels were instrumented to timestamp each exit call and count handler
drains. Both used the same saved guest image from the measurement launcher's
`tip/build/initramfs.cpio` (SHA-256
`d3ec3c74f62e3f8840c6efb15130ff613365a40da1c18b924c2515e679cbddd7`).
All six boots report one roottask build ID in that image and the kernel
build ID of build 7. On each of three fresh four-hart boots
per kernel, the guest ran `teardown-span --teardown-span` 12 times under
single-thread TCG with instruction counting. Each target had 16 threads
and 15 reply waiters. Dropping the first exit of each boot left 33
samples per build. Each row reports a separately pooled median.

| Per-exit measurement | build 7 | With drain batching |
| --- | ---: | ---: |
| First entry to final return | 1,096.3 µs | 1,850.3 µs |
| Time inside the teardown calls | 1,096.2 µs | 825.5 µs |
| Time between calls | 0 µs | 1,024.7 µs |
| Calls / handler drains | 1 / 16 | 2 / 1 |

Every retained candidate exit used one drain. The interval between its
two calls outweighed the reduction in time inside the calls. The 68.8%
increase from first entry to final return crosses the 10% investigation
threshold for that elapsed interval. Time inside the calls fell 24.7%. These
runs leave open the case of a self-reaper that entered a private drain
before terminal batching began.

The original launcher, six serial logs and input hashes are in the local
evidence directory, not in the tree. Each log
identifies the hart count, timer frequency and the thread and waiter
counts for all 12 targets. The per-PID records include warmups, marked `retained=0`, and use
10 MHz clock ticks (0.1 µs per tick). [Exit samples](../tests/rt-budgets/exit-batch-samples.csv)

```perf-evidence
claim: batching reduced observed handler drains but increased median first-entry-to-final-return time in the matched 16-thread exit workload
metric: independently pooled medians over 33 retained exits per kernel
command: teardown-span --teardown-span, 12 targets per boot, 3 boots per kernel
config: both .config SHA-256 9ac375ca5bc53ce8405e903d13f1d5dda726c15e4055006bbf641f38b1c986f5, debug injection off, RV64 QEMU virt, OpenSBI 1.7, 4 harts, 256 MiB, single-thread TCG icount shift=1 sleep=off, RTC clock=vm, 10 MHz guest timebase
baseline: instrumented build 7, 1096.3 us elapsed, 16 drains
result: instrumented build 7 with patch 1cd4e1daec70, 1850.3 us elapsed, one drain; per-PID data in tests/rt-budgets/exit-batch-samples.csv
rollback-threshold: investigate batching and retry time above 10% median elapsed growth on the matched workload
```

### When the final thread staged during the retry interval

A follow-up on the same batching candidate timestamped the owner's incomplete
batch check and the publication of the final staged thread under the thread
vector lock. Three fresh four-hart boots each ran the same 16-thread workload
12 times. The first exit per boot was excluded. All 33 retained exits had
15 of 16 slots staged at the first check. In each case the final thread
staged itself between the first kernel handler's end timestamp and the
second handler's entry timestamp. The end timestamp precedes the return
to roottask. Each exit took two calls and one handler drain.

| Interval | Minimum | Median | Maximum |
| --- | ---: | ---: | ---: |
| First handler end to final thread staged | 7.6 µs | 9.9 µs | 25.7 µs |
| Final thread staged to second handler entry | 998.9 µs | 1,014.8 µs | 1,039.0 µs |
| First handler end to second handler entry | 1,021.9 µs | 1,024.7 µs | 1,052.3 µs |

Each row summarizes the same 33 exits independently. The second call came
about a millisecond after the batch was ready. These timestamps locate the
delay but do not distinguish roottask sleep from scheduling or dispatch.
The raw serial logs, per-PID records and decoder are in
a local directory outside the tree.

```perf-evidence
claim: in the measured 16-thread exits the last thread staged early in the interval between teardown calls
metric: first handler end to final staging and final staging to second handler entry, guest ticks at 10 MHz
command: teardown-span --teardown-span, 12 targets per boot, 3 boots
config: build 7 with batching patch 1cd4e1daec70 and diagnostic timestamps, four-hart RV64 single-thread TCG, icount shift=1
baseline: previous paired candidate measurement, median interval between calls 1024.7 us
result: 33 retained exits, median 9.9 us to final staging and 1014.8 us from staging to retry
rollback-threshold: investigate any change that increases median elapsed teardown time by more than 10% on the paired workload
```

### Waking the retry owner when the batch becomes ready

Three instrumented builds based on build 6 ran the 16-thread exit with
15 reply waiters. The first used the existing teardown. The second batched
its drains and kept the 1 ms retry sleep. The third also allowed a separate
readiness notification to wake the first retry. Before each boot, the controller selected the kernel through
`EMU_KERNEL` and copied the matching roottask archive to
`tip/build/initramfs.cpio`. Archive hashes were recorded at build time.
Only `boot/roottask` differed among archive payloads. No archive hash
was taken at boot. The controller ran the three builds in rotating order,
consistent with the serial log completion times. Each boot ran 12 exits.
Excluding the first exit per boot left 33 per build.

| Per-exit measurement | Existing teardown | Batch and sleep | Batch and readiness wake |
| --- | ---: | ---: | ---: |
| First handler entry to final handler end, median | 1,096.3 µs | 1,850.3 µs | 881.1 µs |
| Time inside teardown calls, median | 1,096.2 µs | 825.5 µs | 834.9 µs |
| Time between calls, median | 0 µs | 1,024.7 µs | 64.5 µs |
| Calls / cumulative handler drains per retained process | 1 / 16 | 2 / 1 | 2 / 1 |

The readiness wake shortened the pooled elapsed median by 52.4% relative
to batching with the sleep. The pooled median was 19.6% lower than existing teardown.
The existing kernel's elapsed median varied across boots (1,096.2,
1,096.3 and 591.5 µs). The corresponding readiness-wake medians were
881.1, 895.0 and 881.1 µs. The third round favoured existing teardown.
The variation among baseline boot medians exceeded the 10% investigation
threshold. The existing and batch-and-sleep pooled medians match the
preceding comparison, from fresh measurements. Each timing row is pooled
independently. The probe counted instrumented handler drains over each
fresh target process's lifetime.
These observations cover ordinary exit on the instruction-counted guest.
They leave the worst-case latency and the private-reaper admission bound open.

The CSV includes the three warmups per build. Time fields are 10 MHz guest
ticks. Both decoders, the instrumentation script, build-time image hashes and
nine serial logs are retained in
a local directory outside the tree. [Per-exit samples](../tests/rt-budgets/exit-ready-samples.csv)

```perf-evidence
claim: waking the first retry reduced median elapsed handler time in the measured 16-thread exit
metric: pooled median elapsed guest time from first kernel handler entry to final handler end, 33 retained exits per build
command: teardown-span --teardown-span, 12 exits on each of 3 boots per build
config: build 6, .config SHA-256 9ac375ca5bc53ce8405e903d13f1d5dda726c15e4055006bbf641f38b1c986f5, RV64 QEMU virt, 4 harts, 256 MiB, single-thread TCG icount shift=1 sleep=off, RTC clock=vm, OpenSBI 1.7, debug injection off, 10 MHz clock
baseline: pooled medians of 1096.3 us with existing teardown and 1850.3 us with drain batching patch 1cd4e1daec70 ported to build 6 (SHA-256 prefix d94e7b23226a)
result: pooled median 881.1 us with readiness patch (SHA-256 prefix 2e91668454dc) on the batching port, one cumulative handler drain per retained process
rollback-threshold: investigate an increase over 10% in pooled median elapsed time against existing teardown on the matched workload
```

### Post-removal cleanup of batched exit and the last-thread notice

The revised candidate keeps the process alive through thread cleanup and
delivery of the last-thread notice. Each target exited with 16 threads and
15 reply waiters. On each of three boots per build, the first of 12 exits
warmed up the guest. The medians below pool the other 33 exits per build.

| Four-hart RV64 build | First handler entry to final handler end, median | Median between calls | Calls / counted drains on each retained exit |
| --- | ---: | ---: | ---: |
| Historical baseline build 1 | 1,204.7 µs | 0 µs | 1 / 1 |
| Baseline build 4 | 1,096.2 µs | 0 µs | 1 / 16 |
| build 4 with cleanup and readiness changes | 897.4 µs | 64.6 µs | 2 / 1 |

All builds used the same probe script, configuration, guest fixture and
initial disk. Each used its own kernel and roottask. The build 4 baseline
and candidate boots ran in alternating order by round. The historical
boots ran afterward. Launch logs include the SHA-256 of the selected
kernel, initramfs and starting disk for each boot. The two serial decoders
agreed on all 108 exits, including warmups. The baseline boot medians at build 4 ranged
from 954.2 to 1,096.3 µs. That spread exceeded 10%. Seven of its 33 exits finished
below the candidate minimum of 664.0 µs, reaching 591.4 µs at the fastest. The candidate median was 897.4 µs
on each boot. The earlier 908.2 µs build 1 measurement timed the inner
call on an earlier image and probe. This series times the enclosing handler
and includes every retry. Each build counted explicit drains in exit,
thread teardown, IRQ reap and IRQ ownership transfer. The measured counts
apply to these sites and this workload. The private
reaper admission case and the worst-case latency remain open.
[Per-exit samples in 10 MHz guest ticks](../tests/rt-budgets/exit-reap-samples.csv)

```perf-evidence
claim: the revised cleanup candidate completed ordinary teardown with one counted drain per retained process
metric: pooled median guest time from first handler entry to final handler end and cumulative counted drains
command: teardown-span --teardown-span, 12 exits on each of 3 boots per build
config: RV64 QEMU virt, 4 harts, 256 MiB, single-thread TCG icount shift=1 sleep=off, 10 MHz guest clock, OpenSBI 1.7, RTC clock=vm, debug injection off, .config SHA-256 9ac375ca5bc53ce8405e903d13f1d5dda726c15e4055006bbf641f38b1c986f5
baseline: build 1 1204.7 us and one drain, build 4 1096.2 us and 16 drains
result: build 4 plus candidate patch with SHA-256 prefix a48ef52dfe16, 897.4 us and one drain on all 33 retained exits
rollback-threshold: investigate a pooled median increase over 10% against the interleaved build 4 baseline; report the historical build 1 comparison separately
```

A follow-up candidate patch on build 5 keeps the exit batch open until
every published creator releases its slot. The guard is part of that
candidate only and is absent from this tree. In nine fresh boots, the same probe
measured all three kernels in rotating order. Each boot supplied 11 retained
exits after one warmup. The elapsed median was 883.6 µs with the creator
guard, 1,096.3 µs on build 4 and 1,204.7 µs on build 1. The guard used
two handler calls and one counted drain for every retained exit. The guard's
three boot medians were 897.6, 883.6 and 883.6 µs. The first build 4 boot
was faster at 591.5 µs. These targets had 15 reply waiters. The workload
did not exercise a newborn stopped during creation. In the candidate such a
thread can still leave the batch waiting for roottask's timed retry.
[Creator-guard samples in 10 MHz guest ticks](../tests/rt-budgets/exit-creator-samples.csv)

```perf-evidence
claim: the published-creator guard completed ordinary teardown with one counted drain on every retained exit
metric: first handler entry to final handler end and cumulative counted drains, 33 retained exits per kernel
command: teardown-span --teardown-span, 12 exits per boot, 3 boots per kernel
config: RV64 QEMU virt, 4 harts, 256 MiB, single-thread TCG icount shift=1 sleep=off, 10 MHz clock
baseline: build 4 1096.3 us and 16 drains, historical build 1 1204.7 us and one drain
result: build 5 plus patch with SHA-256 prefix 8dcad59cba17, 883.6 us and one drain on all 33 retained exits
rollback-threshold: investigate a pooled median increase over 10% against the interleaved build 4 baseline
```

### Process exit with 16 threads with a drain per dying thread

Each dying thread of a process exit waits out the interrupt handlers on the
other harts once, so the 16-thread exit counts 16 drains. The tree at
build 8 was compared with the one-drain historical baseline build 1 on
the same probe workload: three fresh boots per build in alternating order,
12 exits per boot, the first excluded. Both kernels were built with the same
compiler and `.config`, and each used its own roottask on the same starting
disk.

| Four-hart RV64 build | First handler entry to final handler end, median | Boot medians | Calls / counted drains on each retained exit |
| --- | ---: | ---: | ---: |
| Historical baseline build 1 | 1,204.7 µs | 1,204.6, 1,204.7, 1,204.7 µs | 1 / 1 |
| build 8 | 1,094.7 µs | 996.1, 1,096.9, 1,094.7 µs | 1 / 16 |

The median was 9.1% below the historical baseline, so the drains were left
one per thread: sharing one would not recover a regression that the elapsed
time does not show. A build of build 8 with GCC 14.2.0, run the same way,
had a median of 856.5 µs on every boot; it is not the matched comparison.
The workload has 15 reply waiters, no user timers and no extra interrupt
load, and says nothing about the worst case or about a hart held in a long
handler, which each drain waits out.
[Per-exit samples in 10 MHz guest ticks](../tests/rt-budgets/exit-current-samples.csv)

```perf-evidence
claim: with one handler drain per dying thread the 16-thread process exit was not slower than the one-drain historical baseline
metric: pooled median guest time from first handler entry to final handler end, 33 retained exits per kernel
command: teardown-span --teardown-span, 12 exits on each of 3 boots per build, with a disposable handler timestamp and drain count probe
config: RV64 QEMU 11.0.0 virt, 4 harts, 256 MiB, single-thread TCG icount shift=1 sleep=off, 10 MHz guest clock, debug injection off, .config SHA-256 9ac375ca5bc53ce8405e903d13f1d5dda726c15e4055006bbf641f38b1c986f5, xPack GCC 15.2.0
baseline: build 1 1204.7 us and one drain
result: build 8 1094.7 us and 16 drains (-9.1%)
rollback-threshold: share one drain per teardown if the pooled median exceeds the matched build 1 median by more than 10%
```
