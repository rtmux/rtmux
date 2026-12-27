# RTMux Memory-Pressure and OOM Victim-Selection Policy

This note fixes what RTMux does under memory pressure, so the behavior is a
gated policy rather than an open question. It is a section 18 (Core-Path
Realtime Characterization) artifact and is paired with the memory-growth block
in docs/rt-budgets.md and the mem-pressure regression.

## The policy in one sentence

RTMux never selects a victim: memory pressure is resolved by refusing the new
allocation with ENOMEM to the requesting thread, never by reclaiming, paging
out, swapping, or killing any already-admitted process.

## Why there is no victim to select

RTMux backs a mapping with physical memory eagerly, at allocation time. There
is no demand-paging handler: a user page fault against an unbacked address goes
straight to the fatal path, not to a pager that would fault memory in later. So
a mapping either wins its physical pages when it is created or it does not exist
at all.

That single design choice removes the whole reclaim problem:

- There is no page-out or swap path. Once a process owns physical pages, no
  kernel or roottask code path takes them back while the process lives. Memory
  is released only when the owner unmaps it or exits. The one exception is
  memory no thread uses: the default thread stacks roottask keeps mapped, once
  their threads have exited, for a process's next thread. A stack a live thread
  runs on is never taken. A mapping, or the backing of a shared-memory object,
  that fails for want of physical memory or address space first has the kept
  stacks unmapped and tries once more; one that the process's RLIMIT_AS or
  RLIMIT_DATA refuses has only that process's own unmapped (docs/rt-budgets.md,
  "Default stacks kept for reuse"). Any other allocation, and a failure no
  memory would answer, fails as before. The process's next thread then gets a
  new stack.
- There is no OOM killer. Nothing scans for a process to terminate to free
  memory, so no victim-selection heuristic exists to get wrong.
- Admission is the only pressure valve. When the physical quantum allocator is
  exhausted, pa_alloc() returns NULL, the roottask memory path turns that into a
  clean ENOMEM (servers/roottask/mem/mm-map.c, mm-memobj.c), and the requesting
  thread gets the failure. No other process is disturbed.

A system that never reclaims cannot victimize the wrong process. Protected
classes (realtime driver and IST processes, critical servers) are safe by
construction, not by a priority comparison that could be tuned wrong: their
already-allocated working set is never a reclaim target because nothing is ever
reclaimed. The rule that protects them is structural.

## Process creation and the kernel heap

Startup reserves one thirty-second of available RAM for the kernel object heap,
rounded down to a page, with an 8 MiB minimum. When a contiguous extent of the
requested size is unavailable, startup halves the request down to that minimum.
The physical allocator reports free memory separately. Process creation can
therefore return ENOMEM while the physical allocator still has pages available.

In a four-hart, 656 MiB guest, starting 200 idle instances of `cat` reduced
physical free memory from 626524160 to 305049600 bytes, about 1.53 MiB per
resident. The used part of roottask's fixed heap arena (`roottask.heap_used`
in `/sys/kstats`) grew from 256 KiB to 512 KiB over the same interval.
These are guest-wide deltas. They include the cost of eagerly backed mappings.

## What "protected by construction" requires of a realtime process

Because memory is never reclaimed, a realtime process is safe if and only if it
owns its full working set before its deadline-sensitive phase begins. Allocate
(and touch, so the eager backing is committed) up front; after that point a
later burst of pressure from any other process cannot take a page away. A
realtime process that instead allocates lazily during its critical phase is
exposed not to reclaim but to its own allocation returning ENOMEM, which is a
program bug under this policy, not a kernel behavior to tune.

## Current caps and the remaining gap

Per-map admission is the enforced control today, and it applies two per-process
caps. rlimit_blown in servers/roottask/mem/mm-rlimit.c refuses a new mapping
with ENOMEM when it would take the process's address space past its RLIMIT_AS
soft limit, or its private anonymous memory (heap, thread stacks and anonymous
loader segments; not the primary stack) past its RLIMIT_DATA soft limit. The
primary stack has its own cap: setup_mappings in
servers/roottask/mem/as/mmap.c refuses it with ENOMEM when the part it backs
up front is larger than the RLIMIT_STACK soft limit. The RLIMIT_AS and
RLIMIT_DATA check runs
under the address space's write lock, so concurrent mappers of one process
cannot exceed a limit together. A MAP_FIXED replacement is checked on the total
after the replaced ranges are uncharged, and munmap uncharges what it removes,
so the accounting does not drift. If the limits cannot be read the mapping is
refused. Roottask and system mappings are exempt. Since nothing is demand
paged, a mapping is backed when it is created, and the caps bound what a
process can allocate.

Both limits default to RLIM_INFINITY and are inherited across spawn, so a
process that sets neither can still consume physical memory up to global
exhaustion, at which point it, and any concurrent allocator, sees ENOMEM. This
is safe for the protected classes (they are never reclaimed regardless) but it
is not fair: one greedy non-realtime process with no limit can deny memory to
another non-realtime process. Closing that gap means default limits or a
resident-memory budget per class; it does not change the victim-selection
policy, which stays "no victim, admission failure only."

## Regression

tests/userland/rt-latency/mem-pressure.c drives the system into this ENOMEM
boundary and asserts the policy holds. A background hog thread maps and touches
anonymous memory until the map returns MAP_FAILED, while a SCHED_FIFO realtime
thread runs a periodic loop that measures its wake deviation and re-verifies a
canary buffer it committed before the pressure began. It runs as the final
stage of make check-rt, so the whole realtime suite runs under the resulting
pressure.

Pass criteria, all asserted by the probe:

- the hog reaches ENOMEM without a crash, proving admission failure is bounded
  and clean rather than a fault or a panic;
- the canary stays intact through peak pressure, proving no page owned by the
  realtime thread was reclaimed;
- the realtime loop keeps running, proving pressure does not starve it.

The realtime wake deviation is reported but not gated: absolute latency under
QEMU/TCG is inflated by host descheduling of vCPU threads, the same measurement
caveat that applies to every other section 18 block. The gated facts are the
three structural ones above; the latency number is characterization only.
