# `/sys/kstats` — kernel resource gauges

`/sys/kstats` (mode 0444, served by roottask) exports counts of kernel
resources so a test can detect leaks. It is deliberately separate from
`docs/rt-budgets.md`, which `make check-rt-budgets` parses.

## Format

Plain text, one `key=value` per line, `value` an unsigned decimal integer.
Every key appears exactly once. If the kernel call fails the file holds a single
`soul.error=<errno>` line (plus `pa.free_bytes`) instead of the pool keys. The file is a snapshot taken at `open()`;
`lseek(fd, 0, SEEK_SET)` takes a fresh snapshot on the same descriptor, so a
test can resample without opening another connection (which would itself
change connection counts).

The snapshot buffer is sized for every key at its widest value. Should a block
of lines still not fit, that block is left out whole and the file ends with
`kstats.truncated=1`; the key is absent from a snapshot that is complete, so a
reader that finds it knows some gauges are missing rather than zero.

## Source and authority

The kernel exports the pool counters through the `SOUL_STATS` private call
(`kernel/ext/query.c:kext_soul_stats`), gated by `RTMUX_PRIV_CAP_SYSTEM` and
held only by roottask. It returns aggregate counts under `soul_slock`: no object
ids and no pointers, so it is not an enumerate-global-object path. Pools are
named by `KSTAT_SOUL_LIST` in `kernel/include/private/kstats.h`, not by
`soul_t.type` (many pools share type 0 and two share `LIMITS_CHANNEL`).

## Keys

Each kernel object pool `<name>` produces three live-count gauges.

| Key | Unit | Kind |
| --- | --- | --- |
| `soul.<name>.used` | objects in use | live count: returns to baseline when the objects are freed |
| `soul.<name>.reserved` | free objects held back for allocation-free realtime delivery | live count: tracks attached realtime sources |
| `soul.<name>.total` | objects allocated, free or in use | retained capacity: grows with demand and falls back toward recent use, never below the pool's floor (see Allowed exceptions below) |
| `thread.live` | threads | live count of threads that are in some process's thread vector (summed over the process table, each vector under its `vec_slock`); a subset of `soul.thread.used`. The difference is threads whose soul nobody owns: a reap in flight (settles) or a leak. Server dispatch pools add a thread when requests overlap and shed one only past their high-water mark, so `soul.thread.used` itself rises by a few under load and stays; leak tests gate on `soul.thread.used - thread.live`. Not atomic with the pool counters: a thread created or reaped during the read shows as +-1 that settles |
| `timeout.live` | timers | live count of the threads in `thread.live` that own a timeout timer (`thread_t.timeout`, allocated on a thread's first timed wait, freed with the thread); a subset of `soul.timer.used`. Which pool threads have timed out yet depends on scheduling, so `soul.timer.used` moves by +-1 or 2 with no leak; leak tests gate on `soul.timer.used - timeout.live`, which still counts a timer that outlived its thread and every explicit timer |
| `prio.reply_depth` | hops | constant: `CONFIG_PRIO_REPLY_DEPTH`, the most REPLY or SEND hops one priority-propagation walk takes |
| `prio.reply_depth_overflow` | walks | monotonic: priority-propagation walks that reached an IPC hop (REPLY or SEND) past `CONFIG_PRIO_REPLY_DEPTH` and stopped before applying it (`prio_reply_depth_overflow`, `prio_chain_walk` in `kernel/sync/wait.c`), leaving the rest of the chain unboosted at the priority it had; see docs/pi-pc-design.md "REPLY propagation". A rising value means server chains deeper than the bound are being cut off there |
| `timer.<hart>.intr` | interrupts | monotonic: supervisor timer interrupts (`RISCV_INT_STIMER`) hart `<hart>` has taken since boot (`stimer_intr_count`, one relaxed counter per hart, bumped in `arch/riscv/trap-handler.c`). One key per online hart, `<hart>` = 0 .. harts-1. Read per hart without a cross-hart snapshot, so compare deltas on one key, not keys against each other. `nanosleep_1ns_storm` bounds the sleeper hart's delta with it |
| `kheap.allocs` | requests | monotonic: kernel heap allocation requests (`_smalloc`, `_scalloc`, `_scalloc_pgalign`, a `_scalloc_page` the page cache cannot serve, `malloc`, `calloc`, and a growing `_srealloc` or `realloc`; `kernel/object/alloc.c`) made since the boot hart entered its idle loop. Boot-time allocations are not counted. Soul pools grow through `_scalloc`, so a pool growth counts once; an allocation served from a pool's free list does not touch the heap and is not counted |
| `kheap.rt_allocs` | requests | monotonic: the part of `kheap.allocs` made on a realtime path (see "Realtime heap profile" below). Present only in a kernel built with `CONFIG_RT_HEAP_PROFILE` (on by default), so a reader can tell an unmeasured kernel from a clean one. `rt-check` requires it not to move while its probes run |
| `pa.free_bytes` | bytes | live count: free physical memory from `pa_free_size()` |
| `pa.largest_free_run` | bytes | the longest run of contiguous free physical memory, reserved or not, a multiple of the page size: the largest contiguous allocation that can succeed. It is read apart from `pa.free_bytes` (which leaves reserved memory out), so the two are not one snapshot; a value far below `pa.free_bytes` means physical memory is fragmented. Roottask's loader contexts are contiguous (20 KiB for an ordinary spawn, up to 512 KiB for one with large arguments or a long descriptor map), so a spawn that needs a new one larger than this fails with `EAGAIN` and a `spawn: no loader context` line in the log. Computed only for a `/sys/kstats` read, under the physical allocator's lock (interrupts off), by a walk of its free runs of eight pages or more that visits at most 256 of them: exact unless free memory is split into more such runs than that, and then a lower bound |
| `vm.rollback_pages` | pages | Number of pages roottask successfully unmapped while rolling back a partially completed map. |
| `roottask.heap_used` | bytes | how much of roottask's fixed malloc arena (`CONFIG_ROOTTASK_HEAP_SIZE`, `servers/roottask/sys/heap.c`) lies below the bump pointer: backing the allocator has taken and not given back. A size-class block (a request of up to 32,760 bytes, which with its 8-byte header fills a 32 KiB block) is cached for its class and never merged, so this climbs to the peak demand of each class and stays; a mapped block (any larger request, such as the buffers of a spawn with large arguments) is a whole number of pages that goes back to the arena when freed, merges with its neighbours and lowers this when it was at the top. When the arena cannot supply a mapped block, the request is served from memory the size classes already hold if they have room: the unused tail of their current chunk, or a free block of its class or a larger one; that block then stays with its class. A value that keeps rising across `--laps` at the same load is a roottask leak. A value at the arena size does not by itself mean failure, since a free extent below the bump pointer can still serve a request; a request that needs new backing fails with `ENOMEM` when neither the tail nor any free extent holds it (it is larger than `roottask.heap_largest`), and roottask then logs a `nomem:` line with the arena state, while `pa.free_bytes` may still be high |
| `roottask.heap_size` | bytes | the size of that arena |
| `roottask.heap_largest` | bytes | the largest block a request for new backing could still get: the tail above the bump pointer or the largest free extent below it |
| `roottask.loader_context_bytes` | bytes | monotonic: memory roottask has mapped for loader contexts since boot (`servers/roottask/proc/loader-context.c`). A context is kept for reuse and never returned, so this only grows; it is bounded, because each size class may have only so many contexts (64 of 20 KiB, 8 of 40 KiB, 8 of 80 KiB, 4 of 160 KiB, 2 of 320 KiB, 2 of 512 KiB, in all 4,653,056 bytes) and a spawn whose class is used up waits for a context instead of mapping another |
| `loader.images` | loads | monotonic: ELF images roottask's loader has finished loading for a spawn since boot (`elf_load` in `servers/roottask/sys/loader-elf.c`, the executable together with its interpreter); a load that fails, and the probe of an image that is not ELF, are not counted |
| `loader.image_msgs` | messages | monotonic: the `_IO_READ` messages those loads sent to read their images in (`proc_readv`), headers, notes and segments of the executable and its interpreter. Divide its delta by the delta of `loader.images` for the messages per spawn |
| `loader.image_msgs_max` | messages | the most messages one of those loads sent. From the boot cpio, which replies with a whole read at once, a spawn of a dynamically linked executable sends 4 (headers, then all PT_LOADs, of each of the two images) whatever its size; a server that replies in smaller pieces (romfs caps a reply at its receive buffer) costs one more per piece. `spawn-storm` requires at most 4 |
| `tlb.remote_shootdowns` | shootdowns | monotonic: TLB flushes the kernel sent to at least one other hart since boot (`tlb_flush_harts` in `arch/riscv/cpu-pte.c`), for any reason: a PTE change, a page-table free, a load's start |
| `tlb.load_starts` | loads | monotonic: processes created to be loaded (`kext_process_create`) whose first thread started (`mm_load_settle` in `kernel/ext/manipulate.c`, from `kext_process_startup` and the exec image swap) |
| `tlb.load_windows` | changes | monotonic: the PTE changes of those loads that needed a TLB flush, one per `__KSYS_PRIV_MANIPULATE` call that wrote a PTE (the segment and stack mappings, the `mprotect` of the text). Divide its delta by the delta of `tlb.load_starts` for the windows per spawn |
| `tlb.load_shootdowns` | shootdowns | monotonic: the remote shootdowns those loads cost: one per window that flushed other harts, and the one flush of every hart a load owes its start. While a process is being loaded, a change that frees no page flushes only the harts running in its address space, and none usually are |
| `tlb.load_shootdowns_max` | shootdowns | the most remote shootdowns one load took |
| `tlb.load_over_half` | loads | monotonic: loads whose remote shootdowns were more than half their windows. `spawn-storm` requires it not to rise over the storm |
| `icache.remote_syncs` | broadcasts | monotonic: `fence.i` broadcasts to other harts (`cpu_icache_sync_all` in `arch/riscv/cpu-misc.c`), from `mprotect` making written pages executable, `msync(MS_INVALIDATE_ICACHE)` and a load's start, which pays the one a load owes instead of one per text segment |
| `cpiofs.ocbs` | OCBs | live count: open control blocks of the boot cpio service (`servers/roottask/path/cpiofs.c`), one per open file and one per mapped-file object (`servers/roottask/mem/vm-fd.c`): private mappings of one boot file share one object, so the OCB of a later mapping is closed as soon as it is made; returns to baseline once the processes that opened or mapped files are gone and the mapped-file cleaner has retired their mappings. At `CPIOFS_MAX_OCBS` (2048) opens and mappings of boot files fail with `ENOMEM` and roottask logs an `OCB limit reached` line |
| `cpiofs.ocb_mappings` | OCBs | live count: the part of `cpiofs.ocbs` held for mappings rather than client opens |
| `cpiofs.ocb_peak` | OCBs | monotonic: the most OCBs that have been allocated at once since boot |
| `mmapfd.zombies` | objects | live count: mapped-file objects whose last mapping is gone and which wait for the mapped-file cleaner (`servers/roottask/mem/vm-fd.c`) to close their file; each holds an open handle of the server behind the file, a cpiofs OCB for a boot file. Past 50 the cleaner's next pass is forced, so while the cleaner keeps up this stays near 50 under a spawn storm and falls to 0 within a second or two after it; a value far above that means the cleaner is not getting to run |
| `ioserv.disconnects` | notices | monotonic: client-disconnect notifications roottask's own I/O service has handled (`_ioserv_disconnect_handler`). Not a system counter: it is roottask's process-local libc counter, so other servers' disconnects are not included |
| `kstats.truncated` | flag | present, as `1`, only in a snapshot that did not fit its buffer (`synth_kstats` in `servers/roottask/path/sysfs.c`): a block of lines was left out whole, and this is the last line. A complete snapshot has no such key, so a reader that counts keys sees none extra |

The `cpiofs.*` and `mmapfd.zombies` values are read one at a time without a
lock, so one read is not a consistent snapshot of them: a count may be a moment
older than the one next to it.

Pools: `notification`, `sync`, `timer`, `thread`, `connect`, `channel`,
`process`, `global_channel`, `interrupt`, `syncevent`, `fpu`, `credential`,
`limits`, `vthread`, `debug`, `breakpt`, `ssinfo`, `threadname`.

A leak test samples `used` after two warm-up reads (so lazily grown pools have
settled) and requires it to return to its baseline.

## Realtime heap profile

With `CONFIG_RT_HEAP_PROFILE` every counted allocation is charged to the path
that asked for it (`kernel/object/rt-heap.c`, `kernel/include/rt-heap.h`). A
trap handler marks its hart (`pcpu.pc_heap_ctx`) for as long as it runs;
otherwise the kernel call or in-kernel phase in progress (`pcpu.pc_syscall`)
names the path. `kernel_exit` marks its timer drain and reschedules itself, so
they are charged as realtime work whichever call is returning, and a nested
in-kernel `syscall_priv` gives the outer call its phase back on return. These are realtime paths:

| Class | Paths |
| --- | --- |
| `trap` | the external (PLIC) interrupt dispatch, IPIs (taken alone or drained ahead of another interrupt), the FP first-use trap, a user fault (`IN_KCALL_PHASE_FAULT`), and `InterruptWait`, `InterruptMask` and `InterruptUnmask` |
| `ipc` | every message-passing call, `__KSYS_MSG_CURRENT` through `__KSYS_MSG_VERIFY_EVENT` (send, receive, reply, error, read, write, notifications, event delivery) |
| `sched` | `SchedGet`, `SchedSet`, `SchedYield`, `SchedInfo`, the dispatch on the way out of the kernel (`IN_KCALL_PHASE_DISPATCH`), and the `resched` calls in `kernel_exit` |
| `timer` | the supervisor timer interrupt, the deferred timer drain (`timer_pending`, from the idle loop or `kernel_exit`), `clock_catch_up` in `kernel_exit`, and `ClockTime`, `ClockPeriod`, `ClockId`, `TimerSettime`, `TimerInfo` and `TimerTimeout` |

Each such allocation adds one to `kheap.rt_allocs`. The first eight are kept
with their class, kernel call number (or negative in-kernel phase), hart, size
and call site (the caller of the allocator entry point, for `addr2line -e
build/arch/riscv/rtmux-kernel`; `object_grow` for a soul pool growth, where
the call number names the path), and the next `/sys/kstats` read logs each
once:

    rt-heap: realtime-path allocation 1: ctx=ipc call=11 cpu=0 size=32 site=ffffffc08021bf40

The hook runs before the allocator takes `alloc_slock`, takes no lock and does
not allocate. With the option off the trap marks compile to nothing,
`kheap.rt_allocs` is absent and only the `kheap.allocs` add remains.

### Allowed exceptions

These paths may allocate from the kernel heap and are deliberately not
realtime paths in this profile:

| Path | Why it is allowed |
| --- | --- |
| object creation and teardown calls: `ChannelCreate`/`Destroy`, `ConnectAttach`/`Detach` and the connection queries, `ThreadCreate` and the other thread calls, `InterruptAttach*`/`Detach`, `TimerCreate`/`Destroy`, `SyncCreate`/`Destroy` | setup and teardown, done before a realtime loop starts or after it ends; their soul and vector growth is what `soul.*.total` reports |
| the sync calls (`SyncMutexLock`, `SyncCondvarWait`, ...) | outside the trap/IPC/scheduler/timer scope of this profile. A contended PI mutex or a condvar wait with no spare turnstile allocates one (`sync_ts_alloc`, `kernel/sync/wait.c`), as does a robust lock's first holder record; measured with the sync calls classified too, one such allocation (a `SyncCondvarWait` turnstile) happened during boot and none while `rt-check` ran |
| the privileged roottask calls (`__KSYS_PRIV`) | the memory, process and loader manager's own work (address spaces, page tables, loader contexts); none of it is a realtime client path |
| kernel threads and the idle loop outside a kernel call | not on a client's path |

These sites on realtime paths allocate only when a soul pool's free list is
empty, and are counted when they do. A pool does shrink: every 100
allocations its retained size is reset to the most it had in use over them,
and `object_free` returns a soul above that to the heap, never going below the
pool's floor (its `INITSOUL` minimum). Only the floor is capacity a realtime
path can count on after a quiet spell; the `object_alloc_common` and
`object_reserve` retry loops in `scripts/preempt-inventory.txt` are the same
growth, classified there as `peer_dependent` with heap exhaustion as their exit:

| Site | Class | Fires when |
| --- | --- | --- |
| `fpu_first_use` (`arch/riscv/trap-handler.c`), `fpu_souls` | trap | a thread's first FP instruction with no free FP save area |
| `ksys_timer_timeout` (`kernel/time/timer.c`), `timer_alloc` | timer | a thread's first timed wait with no free timer soul |
| `notification_add` (`kernel/ipc/notification.c`), `notification_souls` | ipc | a notification that cannot be merged, with no free or reserved soul |
| `sched_thread` policy change to `SCHED_SPORADIC` (`kernel/sched/dispatch.c`), `ssinfo_souls` | sched | the first switch of a thread to sporadic scheduling with no free soul |
| `new_period` (`kernel/time/timer-core.c`) | timer | `ClockPeriod` changes the resolution while timers are queued (a new wheel) |

Baseline, measured before the gate was added (`make check-rt`, 4 harts):
`kheap.rt_allocs` was 0 at the start of `rt-check` and 0 at its end, so no
site above fired during boot or the probes, in each of three runs. Over the
same window `kheap.allocs` went from 67 to 182: the probes' 115 allocations
were all on the allowed paths.

`rt-abuse` (`make check-rt-abuse`, 4 harts) runs about twenty threads that
each hold a timeout timer, against a timer pool floor that was 12: in three
runs the counter rose by 36, 32 and 13, every one `ctx=timer call=75`, `ksys_timer_timeout`
regrowing the pool after it had shrunk back. The floor is now 64, the floor of
the notification, sync and connection pools, and the counter stays 0 over the
whole `rt-abuse` run, load start-up included, in each run since.

## `/sys/log` — roottask log ring

Not a gauge file, but it lives beside `/sys/kstats`. `/sys/log` (mode 0400, so
`EACCES` for a non-root opener, and for a non-root `stat()` too, since `stat` goes through
the same open path and `/sys` has no separate metadata gate; this is intended) streams roottask's log ring
(`CONFIG_ROOTTASK_SYSLOG_SIZE`, 1 MiB by default). The ring is larger than
roottask's arena, so it is read by absolute 64-bit byte sequence instead of
being copied at `open()`. Open fixes the window the ring holds at that moment,
oldest byte first, newest last; `st_size` is the window length; a read returns
at most 4096 bytes. If roottask logs enough to overwrite part of the window
before it is read, the read fails with `EOVERFLOW`; `lseek(fd, 0, SEEK_SET)`
takes a fresh window. A root caller can add a line with the `_SYS_CMD_LOG_MARK`
message (`struct _sys_cmd_log_mark`, text of at most 128 bytes, logged
through a literal `"%s"`, control bytes such as newline replaced by `?` so one mark stays one
line; a non-root sender gets `EPERM`). Tests: `vfs.c` `sys_log_read`, and `sys_log_wrap`
under `scripts/qemu-regress.sh --mode syslog-wrap`.
