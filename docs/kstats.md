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
| `timeout.live` | timers | live count of the threads in `thread.live` that own a timeout timer (`thread_t.timeout`, allocated with the thread by `thread_create`, or on the first timed wait of a thread made at boot, and freed with the thread); a subset of `soul.timer.used`. Leak tests gate on `soul.timer.used - timeout.live`, which still counts a timer that outlived its thread and every explicit timer |
| `prio.reply_depth` | hops | constant: `CONFIG_PRIO_REPLY_DEPTH`, the most REPLY or SEND hops one priority-propagation walk takes |
| `prio.reply_depth_overflow` | walks | monotonic: priority-propagation walks that reached an IPC hop (REPLY or SEND) past `CONFIG_PRIO_REPLY_DEPTH` and stopped before applying it (`prio_reply_depth_overflow`, `prio_chain_walk` in `kernel/sync/wait.c`), leaving the rest of the chain unboosted at the priority it had; see docs/pi-pc-design.md "REPLY propagation". A rising value means server chains deeper than the bound are being cut off there |
| `ipc.reply_stale_gen_refusals` | refused MsgReplyv calls | System-wide count since boot. The local reply guard found the same numeric rcvid in the caller’s saved record, a different generation (low 32 bits), and another thread serving the current request. |
| `channel.gate_overflows` | records | monotonic: capability-gated global channels whose holder record (`global_channel_t.gate_holders`, `kernel/ipc/channel-gate.c`) filled with more than `GLOBAL_CHANNEL_GATE_HOLDERS` (8) distinct live holder processes (`channel_gate_overflows`). Such a channel stays overflowed until destroyed, and its destroy revokes the gating cap in every process table instead of the recorded ones; see docs/rt-budgets.md "Teardown span against the process table". A rising value means gated channels are delegated more widely than the record covers |
| `timer.<hart>.intr` | interrupts | monotonic: supervisor timer interrupts (`RISCV_INT_STIMER`) hart `<hart>` has taken since boot (`stimer_intr_count`, one relaxed counter per hart, bumped in `arch/riscv/trap-handler.c`). One key per online hart, `<hart>` = 0 .. harts-1. Read per hart without a cross-hart snapshot, so compare deltas on one key, not keys against each other. The `syscall_testing --nanosleep-1ns-storm` fixture reports the sleeper hart's delta as `intr_delta` and checks its upper bound. Each EINTR in the timed loop increments `eintr_retries`, including repeated interruptions of the same sleep. The `--nanosleep-1ns-storm-hog` variant verifies that its extra worker pinned to hart 0 before measurement. If a worker join fails, the fixture reports the worker and pthread error and terminates the test process with a failure status. |
| `timer.expiry.seq` | expiries | monotonic: clock-interrupt timer expiries (`timer_expiry`, `kernel/time/timer-core.c`) that fired at least one timer. The other `timer.expiry.*` keys describe the last of them; an expiry that fires nothing leaves them alone. The boot hart, which runs every expiry, writes them as one record under a sequence count; the read makes one attempt |
| `timer.expiry.torn` | flag | 1 when the record changed while it was read, so the other `timer.expiry.*` keys of this snapshot may come from two expiries; read again |
| `timer.expiry.slots`, `timer.expiry.timers`, `timer.expiry.fires` | slots, timers, timers | the wheel slots the last firing expiry's walk visited, summed over every queue it walked: the monotonic and time-of-day queues, both under `timer_wheel_slock`, and any queue a clock-period change left chained that still holds timers (a queue with none armed is passed without visiting its slots). The icount gate's `timer-expiry-*` rows keep only expiries that began with `timer.expiry.others` at 0, so their counts are of the current monotonic queue alone. Then the timers it examined (each fired timer and the one not yet due that ended a slot), and the timers it fired (at most 51 per interrupt) |
| `timer.expiry.capped` | flag | 1 when that expiry stopped at the per-interrupt fire cap or at a pending top-priority wakeup. The boot hart then arms its next interrupt at most 100 us out to drain the rest, unless it goes idle first: the idle reprogram ignores the flag and sleeps to the next deadline it knows of, which leaves out `CLOCK_SOFTTIME` timers, capped at 50 ms. A due timer of another clock still brings the interrupt within 100 us, but due `CLOCK_SOFTTIME` timers left alone can wait up to 50 ms |
| `timer.expiry.others` | timers | the timers armed, as that expiry began, on queues other than the current monotonic one: the time-of-day queue and any queue a clock-period change left chained. 0 means the walk visited slots of the current monotonic queue alone |
| `timer.expiry.rebuild_slots`, `timer.expiry.rebuild_entries`, `timer.expiry.rebuild_lowers` | slots, timers, count | what that expiry's rebuild of the cached earliest deadline read: the occupied slots of the queues with timers, the timers examined (a slot's leading `CLOCK_SOFTTIME` ones and its first other), and how often the running minimum fell. Counted by a second walk after the rebuild's segment, under the wheel lock, on an instruction-count boot alone (0 otherwise). With more than one hart another can move the time-of-day offset between the two walks (under `clock_slock`, not the wheel lock), so a time-of-day timer's deadline, and with it the count of lowers, can differ from what the rebuild read; the icount gate runs on one hart and keeps only expiries with no timer on any queue but the current monotonic one (`timer.expiry.others` 0), the time-of-day queue and the queues a clock-period change kept chained included. The gate's `timer-expiry-*` rows keep every slot occupied and keep only expiries whose rebuild read 4 slots, 4 timers and one fall, the minimum taken in the first slot read; the shape does not name the timer that gave it |
| `timer.expiry.walk_instret`, `timer.expiry.recompute_instret`, `timer.expiry.drain_instret` | instret units | how far the `instret` counter advanced across that expiry's three interrupts-off segments: the walk with the wheel lock held, the rebuild of the cached earliest deadline with it still held, and the delivery of the recorded fires after it is released, through the end of the batch, which clears its count and gives back the reservations of timers freed while it was pending. Raw counter deltas, not instructions: under QEMU 8.2.2 at `-icount shift=1` the counter advances 2 per instruction, and the icount gate divides by the counter scale it calibrates (`counter-scale`) before its `timer-expiry-*` rows compare them. Read only on an instruction-count boot (`rtmux.icount=`), 0 on any other |
| `kheap.allocs` | requests | monotonic: kernel heap allocation requests (`_smalloc`, `_scalloc`, `_scalloc_pgalign`, a `_scalloc_page` the page cache cannot serve, `malloc`, `calloc`, and a growing `_srealloc` or `realloc`; `kernel/object/alloc.c`) made since the boot hart entered its idle loop. Boot-time allocations are not counted. Soul pools grow through `_scalloc`, so a pool growth counts once; an allocation served from a pool's free list does not touch the heap and is not counted |
| `kheap.rt_allocs` | requests | monotonic: the part of `kheap.allocs` made on a realtime path (see "Realtime heap profile" below). Present only in a kernel built with `CONFIG_RT_HEAP_PROFILE` (on by default), so a reader can tell an unmeasured kernel from a clean one. `rt-check` requires it not to move while its probes run |
| `kheap.used_bytes` | bytes | live count: bytes the kernel holds in kernel heap blocks (`kheap_used_bytes`, `kernel/object/alloc.c`), counted by the allocator (`_sreallocfunc`) inside the `alloc_slock` critical section that changes its free lists, in the block sizes it carves (a request rounded up to 8 bytes, at least 16): the anonymous mappings of `mm_mmap` (`kernel/mm/core.c`) among them, until `mm_munmap`. So a block freed is no longer counted by the time another hart can take it, and a read never counts a reused block twice. The one transient error is a heap growth in flight: the mapping is counted as a block until `_heap_alloc` takes it back out, then the new block is not counted until the allocation returns, at most one growth per hart, each the size of its mapping (a page multiple). Boot-time blocks count, the 16 KiB critical reserve among them; a block served from that reserve counts again while it is held; a page kept for `_scalloc_page` reuse stays counted; soul pools count with their retained capacity, so this rises and falls with `soul.*.total`. Memory given to the heap at boot and the mappings it grows by are free space, not blocks. The heap is a fixed region given to the kernel at boot, so a value that keeps rising at the same load is a kernel heap leak |
| `pa.free_bytes` | bytes | live count: free physical memory from `pa_free_size()` |
| `pa.largest_free_run` | bytes | the longest run of contiguous free physical memory, reserved or not, a multiple of the page size: the largest contiguous allocation that can succeed. It is read apart from `pa.free_bytes` (which leaves reserved memory out), so the two are not one snapshot; a value far below `pa.free_bytes` means physical memory is fragmented. Roottask's loader contexts are contiguous (20 KiB for an ordinary spawn, up to 512 KiB for one with large arguments or a long descriptor map), so a spawn that needs a new one larger than this fails with `EAGAIN` and a `spawn: no loader context` line in the log. Computed only for a `/sys/kstats` read, under the physical allocator's lock (interrupts off), by a walk of its free runs of eight pages or more that visits at most 256 of them: exact unless free memory is split into more such runs than that, and then a lower bound |
| `vm.rollback_pages` | pages | Number of pages roottask successfully unmapped while rolling back a partially completed map. |
| `roottask.heap_used` | bytes | how much of roottask's fixed malloc arena (`CONFIG_ROOTTASK_HEAP_SIZE`, `servers/roottask/sys/heap.c`) lies below the bump pointer: backing the allocator has taken and not given back. A size-class block (a request of up to 32,760 bytes, which with its 8-byte header fills a 32 KiB block) is cached for its class and never merged, so this climbs to the peak demand of each class and stays; a mapped block (any larger request, such as the buffers of a spawn with large arguments) is a whole number of pages that goes back to the arena when freed, merges with its neighbours and lowers this when it was at the top. When the arena cannot supply a mapped block, the request is served from memory the size classes already hold if they have room: the unused tail of their current chunk, or a free block of its class or a larger one; that block then stays with its class. A value that keeps rising across `--laps` at the same load is a roottask leak. A value at the arena size does not by itself mean failure, since a free extent below the bump pointer can still serve a request; a request that needs new backing fails with `ENOMEM` when neither the tail nor any free extent holds it (it is larger than `roottask.heap_largest`), and roottask then logs a `nomem:` line with the arena state, while `pa.free_bytes` may still be high |
| `roottask.heap_size` | bytes | the size of that arena |
| `roottask.heap_largest` | bytes | the largest block a request for new backing could still get: the tail above the bump pointer or the largest free extent below it |
| `roottask.loader_context_bytes` | bytes | monotonic: memory roottask has mapped for loader contexts since boot (`servers/roottask/proc/loader-context.c`). A context is kept for reuse and never returned, so this only grows; it is bounded, because each size class may have only so many contexts (64 of 20 KiB, 8 of 40 KiB, 8 of 80 KiB, 4 of 160 KiB, 2 of 320 KiB, 2 of 512 KiB, in all 4,653,056 bytes) and a spawn whose class is used up waits for a context instead of mapping another |
| `roottask.loader_context_failures` | spawns | monotonic: spawns that failed with `EAGAIN` for want of a loader context since boot (`loader_context_failures`, `servers/roottask/proc/loader-context.c`), every one counted: the `spawn: no loader context` warning it accompanies is rate limited (`root_warn_due`: the first eight, then every 64th), so the log alone gives only a lower bound. The vfs loader-context cases provoke such failures on purpose and print it before and after (`loader-share window begin|end failures=N`); a soak requires none outside that window |
| `roottask.wait_entries` | entries | the `waitpid`/`waitid` calls queued in roottask and not yet answered (`proc_wait_entries`, `servers/roottask/proc/wait.c`): one per blocked waiter, freed when it is answered, unblocked, its process execs, or its process slot is released (`root_process_release`). Back to its earlier value once the waiters of a test are gone |
| `loader.images` | loads | monotonic: ELF images roottask's loader has finished loading for a spawn since boot (`elf_load` in `servers/roottask/sys/loader-elf.c`, the executable together with its interpreter); a load that fails, and the probe of an image that is not ELF, are not counted |
| `loader.image_msgs` | messages | monotonic: the `_IO_READ` messages those loads sent to read their images in (`proc_readv`), headers, notes and segments of the executable and its interpreter. Divide its delta by the delta of `loader.images` for the messages per spawn |
| `loader.image_msgs_max` | messages | the most messages one of those loads sent. From the boot cpio, which replies with a whole read at once, a spawn of a dynamically linked executable sends 4 (headers, then all PT_LOADs, of each of the two images) whatever its size; a server that replies in smaller pieces (romfs caps a reply at its receive buffer) costs one more per piece. `spawn-storm` requires at most 4 |
| `loader.fds` | fds | monotonic: parent fds the loaders tried to dup into children through their servers (`loader_fd`), scanned or listed, including ones refused because the fd was closed or reopened; an fd on a global channel is attached without a dup and not counted |
| `loader.fd_calls` | calls | monotonic: the kernel calls `loader_fd` made for those fds: the lookup that found each, the attach in the child, the dup key and the `_IO_DUP` (3 when the loader refuses the fd: closed, or the key names another cap; a reopened fd the server refuses still sent its `_IO_DUP` and costs 4). 4 per inherited fd; the `_IO_DUP` names the cap the loader checked, so the server refuses a reopened fd itself (`_ioserv_dup_handler`) and no lookup after the dup is needed. `loader inherited fd costs 4 kernel calls` requires the ratio |
| `tlb.remote_shootdowns` | shootdowns | monotonic: TLB flushes the kernel sent to at least one other hart since boot (`tlb_flush_harts` in `arch/riscv/cpu-pte.c`), for any reason: a PTE change, a page-table free, a load's start |
| `tlb.remote_extra_targets` | harts | monotonic: the other harts those shootdowns went to beyond the first of each. A flush of an address space goes only to the harts running it, so with one other hart in the process it does not move; `tlb-flush` in syscall-testing requires that |
| `tlb.refresh_breaks` | entries | monotonic: the marks writers broke on entries whose write access a page refresh in place held (`page_refresh_break` in `kernel/mm/page-refresh.c`), under `as_slock` instead of waiting, so that the refresh merges nothing: a store from user mode or through a user address, and a robust hand-off or a dead owner's cleanup, give the entry `PTE_W` and `PTE_D` back; a transfer into another address space gives it `PTE_W` back as its copy reaches the page, and `PTE_D` with the record of the bytes copied. It moves only while an `msync(MS_INVALIDATE)` or an `mmap()` reload refreshes a page that is being written to; the held refresh cases of pte-partial require it to move, and the case of a short read beside a held refresh requires it not to |
| `tlb.refresh_xfer_marked` | parts | monotonic: the parts a transfer into another address space translated through an entry whose write access a page refresh held, and noted for its copy to break the mark before its first byte there (`mm_map_xfer`); a part the copy does not reach is not broken. The pte-partial cases of a held transfer and of a short read beside a held refresh require it to move |
| `tlb.refresh_flush_timeouts` | calls | monotonic: page refresh calls (`KPAGE_REFRESH`) that gave the write access back with no merge (`EAGAIN`) because a hart had not answered their TLB shootdown within `KREFRESH_WAIT_US` (2 ms) |
| `tlb.refresh_drain_timeouts` | calls | monotonic: those that did so because another hart had not ended, within the same 2 ms, a transfer step that read a tracked entry before the access was taken (`refresh_grace`). The pte-partial case that holds such a step requires it to move |
| `tlb.load_starts` | loads | monotonic: processes created to be loaded (`kext_process_create`) whose first thread started (`mm_load_settle` in `kernel/ext/manipulate.c`, from `kext_process_startup` and the exec image swap) |
| `tlb.load_windows` | changes | monotonic: the PTE changes of those loads that needed a TLB flush, one per `__KSYS_PRIV_MANIPULATE` call that wrote a PTE (the segment and stack mappings, the `mprotect` of the text). Divide its delta by the delta of `tlb.load_starts` for the windows per spawn |
| `tlb.load_shootdowns` | shootdowns | monotonic: the remote shootdowns those loads cost: one per window that flushed other harts, and the one flush of every hart a load owes its start. While a process is being loaded, a change that frees no page flushes only the harts running in its address space, and none usually are |
| `tlb.load_shootdowns_max` | shootdowns | the most remote shootdowns one load took. `spawn-storm` requires at most 1 |
| `tlb.load_icache` | broadcasts | monotonic: the `fence.i` broadcasts to other harts those loads cost (`kext_icache_sync_all` and `mm_load_settle` in `kernel/ext/manipulate.c`): one for each map or `mprotect` that wrote the text of a process still being loaded and had to fence at once, and the one its start pays for all the text it left owed. A load whose images are already in memory writes no text and costs only the one at its start; on one hart a load costs none, since the start fences only its own. Broadcasts the process sends once it runs (its dynamic linker's `mprotect` of `libc.so`) are not counted. `spawn-storm` requires its delta to equal the delta of `tlb.load_starts` (0 on one hart) |
| `tlb.load_icache_max` | broadcasts | the most `fence.i` broadcasts one load took. A load that writes an image's text into memory for the first time (one at boot) fences once per run of text pages it writes, so this reflects the cold loads since boot, not a steady-state spawn |
| `tlb.load_over_half` | loads | monotonic: loads whose remote shootdowns were more than half their windows. `spawn-storm` requires it not to rise over the storm |
| `icache.remote_syncs` | broadcasts | monotonic: `fence.i` broadcasts to other harts (`cpu_icache_sync_all` in `arch/riscv/cpu-misc.c`), from `mprotect` making written pages executable, `msync(MS_INVALIDATE_ICACHE)` and a load's start, which pays the one a load owes instead of one per text segment. The part loads cost is `tlb.load_icache`; the rest is the system's own, a spawned child's dynamic linker among it |
| `cpiofs.ocbs` | OCBs | live count: open control blocks of the boot cpio service (`servers/roottask/path/cpiofs.c`), one per open file and one per mapped-file object (`servers/roottask/mem/vm-fd.c`): private mappings of one boot file share one object, and a duplicate identify-only hit allocates no OCB; returns to baseline once the processes that opened or mapped files are gone and the mapped-file cleaner has retired their mappings. At `CPIOFS_MAX_OCBS` (2048), opens and mappings requiring a new OCB fail with `ENOMEM` and roottask logs an `OCB limit reached` line; a duplicate identify-only hit needs no new OCB |
| `cpiofs.ocb_mappings` | OCBs | live count: the part of `cpiofs.ocbs` held for mappings rather than client opens |
| `cpiofs.ocb_peak` | OCBs | monotonic: the most OCBs that have been allocated at once since boot |
| `mmapfd.zombies` | objects | live count: mapped-file objects whose last mapping is gone and which wait for the mapped-file cleaner (`servers/roottask/mem/vm-fd.c`) to close their file; each holds an open handle of the server behind the file, a cpiofs OCB for a boot file. Past 50 the cleaner's next pass is forced, so while the cleaner keeps up this stays near 50 under a spawn storm and falls to 0 within a second or two after it; a value far above that means the cleaner is not getting to run |
| `mmapfd.objects` | objects | live count: mapped-file objects, `mmapfd.zombies` included; each holds one connection to the server behind its file, so a test that finds `soul.connect.used` above its baseline can tell a connection roottask keeps for a mapping from one held elsewhere |
| `mmapfd.handoffs` | passes | monotonic: cleaner passes that sent a call on to a pass of their own as they let the cleaner go, instead of leaving the work to the stale timer: they found a request made while they ran (a zombie added after their walk, or a timer or notification call that met the running pass), or their walk stopped early after the list kept changing under it |
| `mmapfd.stranded` | requests | monotonic: times the cleaner was left with work and no call owed, because a notification could not be sent and the stale timer could not be armed, a pass could not reserve a pool thread and the timer could not be armed for its retry, or the timer could not be armed for the zombies a pass left. The zombies then wait for the next request, which sends; a value above 0 says why zombies outlived their time |
| `mmapfd.private_maps` | mappings | monotonic: private file mappings roottask resolved or refused (`vm_open_fd`), first or repeated, of any server; one refused before it reaches the server (a stale fd) adds no message |
| `mmapfd.private_map_msgs` | messages | monotonic: messages those mappings sent the file's server, including `_IO_MMAP` retries, fallback `fstat` and mount-flags devctl, and closes of duplicate bindings. Boot cpio and romfs identify an already-held file without binding a connection, costing one message; if another file from the same server is held, a first map can require an identification request followed by a binding request. `fdmem private map costs one message` checks a repeated map and requires no net change in `soul.connect.used`, and that the first map sent at most two messages (no `fstat` or devctl) |
| `mmapfd.debug_setname_done` | callbacks | debug-inject builds only: `fdmem_done` calls from a tracked `vm_fd_setname` that took the mutex, counted before it checks whether the object is still referenced; concurrent untracked calls may be omitted |
| `mmapfd.object_peak`, `mmapfd.zombie_peak` | objects | `CONFIG_INSTRUMENTATION` on RISC-V only: independent boot-lifetime peaks recorded when mapped-file objects are created or enter the zombie list. Object count includes zombies; the two peaks need not have occurred together. These are observed peaks, not capacity bounds |
| `mmapfd.precheck_samples`, `mmapfd.precheck_steps` | searches, nodes | `CONFIG_INSTRUMENTATION` on RISC-V only: cumulative private-map server-key prechecks and tree nodes examined; excludes the separate file-identity lookup |
| `mmapfd.precheck_ticks` | ticks | `CONFIG_INSTRUMENTATION` on RISC-V only: cumulative elapsed `rdtime` ticks across private-map prechecks, including preemption |
| `mmapfd.precheck_snapshot_valid` | flag | `CONFIG_INSTRUMENTATION` on RISC-V only: 1 when the precheck counters form a coherent snapshot; 0 means a concurrent writer prevented one within the bounded read attempts and the precheck counters are zero. The separate `mmapfd.precheck_ticks_per_sec` frequency remains valid |
| `mmapfd.precheck_max_steps`, `mmapfd.precheck_max_vector` | nodes, slots | `CONFIG_INSTRUMENTATION` on RISC-V only: independent boot-lifetime maxima for nodes examined in one precheck and vector length at precheck entry. Vector length is diagnostic context, not the indexed lookup's work count; these maxima need not describe the same search |
| `mmapfd.precheck_max_nodes` | nodes | `CONFIG_INSTRUMENTATION` on RISC-V only: greatest number of indexed identified mapping objects observed at precheck entry |
| `mmapfd.precheck_max_ticks`, `mmapfd.precheck_ticks_per_sec` | ticks, ticks/s | `CONFIG_INSTRUMENTATION` on RISC-V only: maximum elapsed `rdtime` ticks for the private-map server-key precheck while holding `fdmem_mutex`, and the `rdtime` frequency. The sample excludes the file-identity lookup, mutex acquisition, condvar waits, metric stores and unlock; elapsed time includes preemption and is not a hardware worst-case bound |
| `mmapfd.hold_segments`, `mmapfd.hold_ticks`, `mmapfd.hold_max_ticks` | segments, ticks, ticks | `CONFIG_INSTRUMENTATION` on RISC-V only: count, cumulative elapsed ticks and maximum elapsed ticks for interior `fdmem_mutex`-held segments. A condition wait and the cleaner's unlocked close split segments. Each segment starts after acquisition and ends before the statistics stores and unlock or wait; it includes preemption and excludes mutex acquisition and time blocked in the wait. Preemption in the excluded edge gaps is unmeasured, and the stores lengthen the critical section. Cross-hart clock skew on migration can affect either direction, including positive skew that the backwards counter cannot detect. The frequency is `mmapfd.precheck_ticks_per_sec`. These samples are not complete hold times or hardware worst-case bounds |
| `mmapfd.hold_clock_backwards` | segments | `CONFIG_INSTRUMENTATION` on RISC-V only: segments whose end `rdtime` was below their start; those segments contribute zero elapsed ticks and invalidate interpreting the maximum as a complete observation |
| `mmapfd.hold_snapshot_valid` | flag | `CONFIG_INSTRUMENTATION` on RISC-V only: 1 when hold counters form a coherent snapshot; 0 means a concurrent writer prevented one within the bounded attempts and the hold counters are zero |
| `roottask.connections` | connections | live count: roottask's own connections, fd and side channel, `mmapfd.objects` among them, counted by a walk of its connection vectors for each read. A connection whose channel is gone (its server died) is left out, so this tells a connection roottask keeps to a live server from one another process keeps, not one to a dead server |
| `roottask.connections_stale` | connections | live count: roottask's own connections whose channel is gone (their server died), from the same walk; such a connection shows in `soul.connect.used` but not in `roottask.connections` |
| `roottask.connections_partial` | flag | 1 when the walk ran out of endpoint capabilities, else 0: `roottask.connections` is still exact, but `roottask.connections_stale` then counts only the stale connections seen before that |
| `ioserv.disconnects` | notices | monotonic: client-disconnect notifications roottask's own I/O service has handled (`_ioserv_disconnect_handler`). Not a system counter: it is roottask's process-local libc counter, so other servers' disconnects are not included |
| `kstats.truncated` | flag | present, as `1`, only in a snapshot that did not fit its buffer (`synth_kstats` in `servers/roottask/path/sysfs.c`): a block of lines was left out whole, and this is the last line. A complete snapshot has no such key, so a reader that counts keys sees none extra |
| `exit.reap_max_ns` | ns | high-water mark: the longest roottask has taken to destroy the threads of a process whose exit it started (`proc_exit_finish`, `servers/roottask/proc/exit.c`: an `_exit`, a SIGKILL roottask carries out, a `/proc` kill, a failed exec, and the loader shell every exec retires), from the first destroy pass to the last. Each pass that leaves a thread behind is followed by a 1 ms pause; an exit still at it after 100 passes is logged with a line for each thread it has left (tid, state, last kernel call, flags, the object it waits on), and again every 1000. After 10000 passes (`EXIT_PASSES_MAX`) the threads are logged once more and the exit is left to a retry timer that makes a pass every 100 ms until they are gone, so the time counted here is then about 10 s |
| `exit.reap_over_100ms` | exits | monotonic: those exits that took over 100 ms. A soak that kills busy processes reads this to see whether any reap was slow without scraping the log |
| `exit.terminate_repeats` | notices | monotonic: process-end notices roottask got for a process whose cleanup another notice had already begun or finished (the reap notice the kernel posts for a child when its parent is destroyed, after the child's own last-thread notice). One that arrives while that cleanup runs is dropped, and the cleanup's own end reaps; one that arrives after it reaps. Before, either ran the cleanup a second time. `a failed load's cleanup runs once when its spawner is reaped` waits for it to rise inside a held `loader_exit` |
| `exit.lost_notices` | notices | monotonic: process-end notices that roottask's reaper (`servers/roottask/proc/reaper.c`) sent again, each for a process found on two passes five seconds apart with every thread gone, not a zombie and no cleanup running. A process still so later counts again. 0 unless a notice was lost; one whose reap is only slow does not count, as its threads still do. `--lost-death-notice` (mode `debug-inject`) drops one |

A receive, an unblock notification or MsgCurrent can supply the saved record.
A late reply after cancellation can therefore increase the refusal count.
Lookup misses, claim retries, MsgError and follow-up reads or writes are excluded.
Worker handoffs can lack a matching record, MsgCurrent can adopt a newer
request, and virtual or network clients bypass the check. A zero count cannot
establish correct delivery of all replies.

Roottask omits `ipc.reply_stale_gen_refusals` if its separate SYSTEM private
query fails. The normal kill-busy checks sample the counter before each set of
rounds, before starting the background spawner when present. A failed foreground
check or spawner startup reports the system-wide delta from that baseline. If
the background spawner reports a failure, the parent samples again after joining
it. The diagnostic shows `unavailable` if either sample is missing. Concurrent
processes can contribute to the delta.

The `cpiofs.*` and `mmapfd.*` values are generally read one at a time without a
lock, so one read is not a consistent snapshot of them: a count may be a moment
older than the one next to it. The precheck and hold counters each use their own
bounded coherent snapshot and validity flag; neither group is atomic with the
other, and the frequency is read separately.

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
| a new entry queued by another process's `MsgSendNotification` (`notification_add`, marked `RT_HEAP_CTX_EXEMPT`) | bounded per channel by `CHANNEL_FOREIGN_NOTIFICATIONS_MAX`, and a flood up to it is a client's own abuse of a server; the realtime notification sources (timers, interrupts, disconnect and death notices) reserve their souls instead. A realtime client's foreign notification that finds the pool dry is therefore not counted either |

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
| `fpu_first_use` (`arch/riscv/trap-handler.c`), `fpu_souls` | trap | the first FP instruction of a thread made at boot, with no free FP save area |
| `ksys_timer_timeout` (`kernel/time/timer.c`), `timer_alloc` | timer | the first timed wait of a thread made at boot, with no free timer soul |
| `notification_add` (`kernel/ipc/notification.c`), `notification_souls` | ipc | a notification from the channel's own process or the kernel that cannot be merged, with no free or reserved soul (another process's is an allowed exception, above) |
| `sched_thread` policy change to `SCHED_SPORADIC` (`kernel/sched/dispatch.c`), `ssinfo_souls` | sched | the first switch of a thread to sporadic scheduling with no free soul |
| `new_period` (`kernel/time/timer-core.c`) | timer | `ClockPeriod` changes the resolution while timers are queued (a new wheel) |

Every thread `thread_create` makes brings its timeout timer and FP save area with
it (136 and 272 bytes, 408 a thread beside its `thread_t`), so neither the first
timed wait nor the first FP instruction of such a thread grows a pool; the two
rows above fire only for the threads the kernel makes at boot.

Baseline, measured before the gate was added (`make check-rt`, 4 harts):
`kheap.rt_allocs` was 0 at the start of `rt-check` and 0 at its end, so no
site above fired during boot or the probes, in each of three runs. Over the
same window `kheap.allocs` went from 67 to 182: the probes' 115 allocations
were all on the allowed paths.

`rt-abuse` (`make check-rt-abuse`, 4 harts) runs about twenty threads that
each hold a timeout timer, against a timer pool floor that was 12: in three
runs the counter rose by 36, 32 and 13, every one `ctx=timer call=75`, `ksys_timer_timeout`
regrowing the pool after it had shrunk back. The floor is now 64, the floor of
the sync and connection pools, and the counter stays 0 over the
whole `rt-abuse` run, load start-up included, in each run since.

The notification pool retains 320 entries: the 256-entry foreign queue limit
plus the former 64-entry baseline. This capacity is shared with reserved and
other queued notifications, so larger combined loads may still allocate on
the IPC path.

## Soak census

A soak (`syscall_testing --soak SECONDS LAPS INTERVAL`, `tests/userland/soak.c`;
`scripts/qemu-regress.sh --mode soak`, `make check-soak HOURS=N` or
`MINUTES=N`, and the proxy of about 31 minutes bounded by laps, `make check-laps
LAPS_MODE=soak LAPS=8`) runs the full suite in laps, as `--laps` does, under
rt-abuse's periodic critical task, and samples these gauges every INTERVAL
seconds (60 by default). `.github/workflows/soak.yml` runs the proxy nightly and
the day-long soak weekly. `scripts/soak-check.py` judges the samples against the
table below.

Three processes, so that no suite case can reap, signal or close what the soak
needs: the supervisor takes the census (`leak.c` `leak_census`, at SCHED_FIFO
40, above the suite's threads and below the critical task, opening `/sys/kstats`
for each sample only, since its server has a fixed pool of open files that a
suite case counts; while a sample runs, its descriptor and the `/proc`
directories it reads hold connections, so the supervisor keeps a census sequence
in the soak's shared page, odd while a sample is held and until roottask has
retired those connections, and a suite case that compares `soul.connect.used` or
the notification gauges with a baseline reads them with `kstats_quiet`, which
accepts a read only when the sequence was even and did not move across it; with
no soak running that is one plain read); the critical task, SCHED_FIFO 60 with a
1 ms period on an absolute deadline (`rt-abuse.c` `rta_next_period`); and the
workload, the laps of `--laps` with their gauge comparison between laps. A soak
whose census or critical task cannot get its priority fails (`prio_failed`, or
no critical-task start): an unboosted census is starved for seconds by a suite
case on one hart, and its samples would then measure the suite's scheduling, not
the system.

The census lines are not event lines (`docs/event-format.md`): their keys are the
dotted `/sys/kstats` keys, outside the event grammar's key syntax. Values are
decimal integers.

    census begin seconds=S laps=L interval_s=I period_ns=P budget_ns=B stop_timeout_s=T
    census sample=K t_ms=T soul.thread.used=... census.errors=E crit.periods=... census.ns=...
    census end samples=N t_ms=T work_t_ms=W unreadable=U workload_status=W critical_status=C prio_failed=F postponed=H periods=P misses=M max_ns=X

`t_ms` is the time since the first sample, taken before the workload starts; the
last is taken as soon as the workload's exit is seen (`work_t_ms`), and the end
line follows once the critical task has stopped (within `stop_timeout_s`). A
sample due while one was late is skipped, not taken early, so a gap shows in
`t_ms`. A case that takes all the memory there is (`stack-cache`) holds the
census off meanwhile with `soak_census_hold`, since a sample taken then would
show its fill as a loss: a sample that comes due is taken as the case lets go,
or after 25 s at the latest, which is within the half interval a sample may be
late, and `postponed` counts them. A loss that outlasts the case is sampled as
any other. A sample carries, from `/sys/kstats`, every key of the tolerance table
that the file has; then `thread.unowned` (`soul.thread.used` - `thread.live`)
and `timer.unowned` (`soul.timer.used` - `timeout.live`), the counts the leak
tests gate on; from `/proc`, `proc.count` (processes whose `/proc/<pid>/fd` was
read), `fd.total` (the entries of those directories, the census's own included)
and `proc.gone` (processes listed that exited before their directory was read:
`/proc/<pid>` is gone too); `census.errors`, the reads that failed (the
snapshot, one that filled the census's 4 KiB buffer, `/proc` itself, a live
process's fd directory, or a line too long), which also makes the sample count
as `unreadable`, and when `/proc` cannot be read `proc.count` and `fd.total`
are -1; from the critical task, `crit.periods`, `crit.misses` (wakes over the
budget), `crit.episodes` (runs of wakes over half the budget) and
`crit.window_ns` (the latest wake since the previous sample); and `census.ns`,
what the sample cost.

Beside the census the log carries, from the workload, `lap=N suite=S
pa.free_bytes=.. roottask.heap_used=.. heap.bytes_in_use=..
kheap.used_bytes=..` after each suite (the last locates the suite whose kernel
heap changed) and `lap=N heap bytes_in_use=B bytes_peak=P morecore=M` at each
lap's end (the suite process's own allocator, `<sys/mallocstats.h>`), and the
`loader-share window begin|end failures=N` lines around the vfs cases that make spawns fail for want of a
loader context on purpose; and, from the critical task when it stops, `soak
critical: lateness p50_ns=.. p99_ns=.. p999_ns=.. max_ns=.. late_run_periods=..
late_run_t_ms=..`: the percentiles as the upper edge of a 12.5 %-wide bucket,
the exact worst wake, and the longest run of consecutive wakes each more than a
period late (the periods one stall cost) with when it began.

### Soak census tolerances

`scripts/soak-check.py` reads this table and the two lines below it; a series
here is required in every sample, and a negative value in any sample (a census
read that failed) fails the run. Warm-up is in minutes; Value, Band and Lap are
in the series' unit; Trend and Window in units per hour, Lap per lap.

- `level`: after its warm-up every sample is within Band of the centre. The
  centre is Value when that is a number or `first` (the first post-warm-up
  sample), so a level whose invariant is a value is held to it, and otherwise
  the median of the post-warm-up samples. The Theil-Sen slope of the
  post-warm-up samples taken while the laps run (the median of the slopes
  between every pair; it follows the level the series returns to between the
  suite's transient peaks, not the peaks) is within Trend; for a series that has a
  per-lap minimum limit, the whole-run fit takes the lap minima (one point per
  lap, at the time it was taken) instead of every sample, once three laps follow
  the warm-up (with fewer, every sample is fitted, as for other series; `--measure`
  prints both as `whole_slope` and `floor_slope`), since bursts that fall
  late in a run can lift a sample fit past Trend while the level they return to
  stays flat (a scheduled run failed `proc.count` +10.5/h that way with every lap
  minimum unchanged). So is that of every
  rolling window of them: a leak that grows for a while and then stops leaves
  a whole-run fit flat. The fits leave out the first sample, before the
  workload, and the last, at its exit, which see its memory and threads come
  and go at once; the band holds them too. The baseline of each lap whose
  samples all follow the warm-up, its minimum, may rise at most Lap a lap (the
  Theil-Sen slope over the laps). A fit needs 10 post-warm-up samples taken
  in the laps, and half the run's samples and time.
- `counter` never decreases between samples, warm-up included (a reset);
  `progress` rises between every two; `zero` is 0 throughout; `ceiling` stays
  at or under Band throughout.
- `lapend` is a value the workload prints after each suite (`lap=N suite=S
  pa.free_bytes=.. heap.bytes_in_use=..`, `leak.c` `leak_suite_delta`), taken
  after the last suite of each lap. It is a baseline at the same point of every
  lap, whatever the census's cadence. Its Theil-Sen slope over the laps after
  the first may move in the leak's direction by at most |Lap| a lap: up for a
  positive limit, down for a negative one.

Rolling windows: 10 minutes.
Loader-share window: 26 failures.

The second line is the exact number of `roottask.loader_context_failures` the
vfs loader-context cases cause between their `loader-share window begin` and
`end` lines each lap. Outside those windows the count must not move: the
failures between the first sample and the last are the sum of the windows'.

| Series | Kind | Warm-up | Value | Band | Trend | Window | Lap | Measured (8 laps, a census a second) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `soul.thread.used` | level | 5 | - | 260 | 69 | 200 | 1 | median 41, max deviation 130; steepest 25-minute window 18.0/h, 10-minute window 83.9/h, lap-minimum slope 0.5 a lap |
| `thread.live` | level | 5 | - | 260 | 69 | 200 | 1 | as `soul.thread.used` |
| `thread.unowned` | level | 5 | 0 | 1 | - | - | - | 0 in every sample; the band is the documented +-1 of a read racing a create or reap |
| `soul.timer.used` | level | 5 | - | 260 | 61 | 200 | 1 | as `soul.thread.used`, one or two below it: every thread `thread_create` makes holds its timeout timer, so the count follows the live threads (one 8-lap proxy run: 172 threads, 171 timers at its peak) |
| `timeout.live` | level | 5 | - | 260 | 61 | 200 | 1 | as `soul.timer.used` |
| `timer.unowned` | level | 5 | first | 1 | - | - | - | 1 in every sample but one 2 in the first lap; the band is the documented +-1 |
| `soul.sync.used` | level | 0 | 0 | 0 | - | - | - | 0 in every sample, warm-up included |
| `soul.notification.used` | level | 5 | 0 | 10 | - | - | - | 0 but for transients up to 5 |
| `soul.connect.used` | level | 5 | - | 330 | 24 | 200 | 0.5 | median 14, max deviation 165; 7.5/h, 86.7/h; lap minima flat until the lap 6 leak below, 0.3 a lap with it |
| `soul.channel.used` | level | 5 | - | 18 | 10 | 48 | 0.5 | median 17, max deviation 9; 0/h, 8.6/h, 0 a lap; -5.0/h in one later proxy's whole-run fit |
| `soul.process.used` | level | 5 | - | 130 | 10 | 110 | 0.5 | median 13, max deviation 65; 3.0/h, 51.5/h, 0 a lap |
| `proc.count` | level | 5 | - | 140 | 9.2 | 90 | 0.5 | median 12, max deviation 65; 3.8/h, 45.0/h, 0 a lap |
| `fd.total` | level | 5 | - | 530 | 120 | 630 | 2 | median 50, max deviation 261; 15.0/h, 312.1/h, 0.7 a lap |
| `pa.free_bytes` | level | 5 | - | 160000000 | 77000000 | 290000000 | - | median 186536000, max deviation 76636160 (a census inside a kill-busy 64 MiB MAP); 21029281/h, 101589392/h; per lap see `lapend` |
| `pa.free_bytes` | lapend | - | - | - | - | - | -150000 | falls 49152 to 53248 bytes a lap (73728 once, in an earlier run) |
| `heap.bytes_in_use` | lapend | - | - | - | - | - | 180000 | the suite process's own heap, rising 88008 to 88072 bytes a lap |
| `pa.largest_free_run` | level | 5 | - | 68000000 | 0 | 0 | - | 122605568 but in a census inside kill-busy's 64 MiB MAP (8 of 1754 samples, one a lap): 67108864 less; slopes 0/h. The band passes that dip and no more; a fragmentation that stays for a rolling window's samples, however small, tilts the fits, which the dips cannot |
| `kheap.used_bytes` | level | 5 | - | 1400000 | 410000 | 1200000 | 19000 | median 6789960, max deviation 571832; 76585/h, 407986/h, 3794 a lap at first; later 8-lap proxies read 5400 to 9500 a lap (see Lap, under the tolerance rules) |
| `kheap.rt_allocs` | level | 5 | first | 0 | - | - | - | 0 in every sample: the FP save area and the timeout timer come with each thread (before, four 288-byte first-FP-use trap allocations a boot, ctx=trap call=52), and the suite's `--notification-flood`, whose foreign sends grew the notification pool by about 28 souls a lap while its floor was 64, is an allowed exception (before, those counted, ctx=ipc call=20) |
| `kheap.rt_allocs` | counter | 0 | - | - | - | - | - | |
| `roottask.heap_used` | level | 5 | - | 1600000 | 0 | - | - | median 524288, max deviation 786432 |
| `roottask.loader_context_bytes` | level | 5 | first | 0 | - | - | - | 2252800 from 3.3 minutes on |
| `roottask.loader_context_bytes` | counter | 0 | - | - | - | - | - | |
| `roottask.loader_context_failures` | counter | 0 | - | - | - | - | - | 26 a lap, all inside the loader-share windows |
| `cpiofs.ocbs` | level | 5 | - | 50 | 14 | 54 | 0.5 | median 10, max deviation 25; 2.6/h, 26.7/h, 0.2 a lap |
| `mmapfd.zombies` | level | 5 | 0 | 6 | - | - | - | 0 in every sample; up to 3 in an earlier run |
| `kheap.allocs` | counter | 0 | - | - | - | - | - | |
| `census.errors` | zero | 0 | - | - | - | - | - | |
| `crit.periods` | progress | 0 | - | - | - | - | - | |
| `crit.misses` | zero | 0 | - | - | - | - | - | |
| `crit.episodes` | counter | 0 | - | - | - | - | - | |
| `crit.window_ns` | ceiling | 0 | - | 115000000 | - | - | - | the soak's QEMU functional threshold (`SOAK_BUDGET_NS`), not a 1 ms real-time claim; worst wake 68444400 over three 8-lap soaks (docs/rt-budgets.md) |
| `census.ns` | ceiling | 0 | - | 850000000 | - | - | - | worst sample 422569900 ns |

How these were measured: an 8-lap soak (`scripts/qemu-regress.sh --mode soak
--laps 8 --soak-interval 1`, one hart, a 256 MiB TCG translation cache, the
reference host), with the census taken every second rather than every minute.
Its 1798 samples see the suite's transient peaks about as often as a day-long
run's 1440 do. Each figure is the worst over every offset of a one-minute
resampling, the cadence of a real soak. Where the table had a figure from the
earlier 8-lap measurement (1988 samples, the same method), the larger is kept.
`scripts/soak-check.py --measure LOG --warmup 5 --window W` prints them. The
earlier measurement's first run found a leak, not noise: the `sync` suite left
four joinable threads unjoined each lap. The `pa.` rows were measured again
(1754 samples, the same method) once kill-busy's 64 MiB MAP cases joined the
suite, after a proxy's census landed in one. Since the soak moved to QEMU's
instruction-count clock (docs/rt-budgets.md), on which a lap takes about 2.5
minutes of guest time instead of 3.9, the rows were checked against an 8-lap
soak there (1182 samples, the same method) and, where twice its figure was
larger, raised to it: the windows of the thread, timer, connect, channel,
`pa.free_bytes` and `kheap.used_bytes` rows, the bands of `proc.count` and
`kheap.used_bytes`, and the lap limit of `fd.total`. Its figures for those
rows (the Measured column keeps the host-clock soak's): steepest 10-minute
window 96.0/h for the thread and timer rows, 100.0/h for `soul.connect.used`,
12.0/h for `soul.channel.used` (a later 8-lap proxy run on a CI runner reached 24.0/h, four channels in one window, with a flat whole-run slope and lap minima, and a local one 15.0/h; the window was set to twice the larger), 141269548/h for `pa.free_bytes` and
564504/h for `kheap.used_bytes`; max deviation 66 for `proc.count` and 664992
for `kheap.used_bytes`; lap-minimum slope 1 a lap for `fd.total`.

- **Warm-up.** Every series reaches the level it then returns to by the end of
  the first lap (3.9 minutes on the host's clock, about 2.5 on the
  instruction-count clock): the timer pool and roottask's arena by the start
  of the second, the loader contexts after 3.3 minutes on the host's clock and
  2.0 on the instruction-count clock (`kheap.rt_allocs` is 0 throughout). Five minutes covers the first lap at a census a minute on
  either clock.
- **Band.** Twice the largest deviation from the post-warm-up median, rounded
  up to two significant figures (the tree's convention for a QEMU functional
  bound, as `RTA_BUDGET_NS`). The deviations are the suite's transient peaks: a
  case that holds a hundred threads, a process table filled to 77, or
  kill-busy's `kill_during_file_read` and `kill_during_peer_map`, each of which
  holds a 64 MiB MAP for about 65 ms. A census that lands in one sees
  `pa.free_bytes` about 77 MB below its median (the MAP, and the case's
  processes beside it) and `pa.largest_free_run` exactly 64 MiB short. That
  band is the MAP rounded up, not twice it, which would pass any
  fragmentation; a constant series' Theil-Sen fits stay 0 through a dip, so
  Trend and Window 0 still catch one that lasts for a rolling window (a loss
  that begins in the run's last few minutes can end it unfitted).
- **Trend.** Twice the steepest Theil-Sen slope over every 25-minute window of
  the post-warm-up samples (62 windows at each offset: the length of the
  proxy on the host's clock, about 31 minutes, past its warm-up). On the
  instruction-count clock the proxy is about 20 minutes of guest time, too
  short for such a window, and a 15-minute whole-run fit of about 16 samples
  swings further: twice the steepest whole-run slope at a census a minute,
  from every one-second offset of both 8-lap soaks, raised the thread, timer,
  connect, process, `proc.count`, `fd.total`, `pa.free_bytes` and
  `kheap.used_bytes` rows (the steepest, on the instruction-count clock: 34.3/h
  for the thread rows, 30.1/h for the timer rows, 12.0/h for
  `soul.connect.used`, 60.0/h for `fd.total`, 38017053/h for `pa.free_bytes`,
  200267/h for `kheap.used_bytes`; on the host's clock 5.0/h for
  `soul.process.used` and 4.6/h for `proc.count`). The channel row's bound
  is not from the offsets above: it is twice the -5.0/h fitted over 16 samples,
  at a census a minute, by one 8-lap proxy on the instruction-count clock on
  the reference host, in which the count wandered between 16 and 21. It falls
  as often as it rises. The Lap column still catches a leak of a channel a lap;
  one under half that passes an 8-lap proxy. A day-long fit is far tighter than
  these, so the bounds are loose for it.
- **Window.** Ten minutes is the shortest window that holds the fit's 10
  samples at a census a minute, and spans two laps on the host's clock (3.9
  minutes each) and about four on the instruction-count clock (about 2.5), so
  the lap's own cycle averages out. Twice the steepest slope over every such window
  (260 at each offset).
- **Lap.** Twice the largest Theil-Sen slope of the lap minima at a census a
  minute, from every offset. A series whose lap minima never moved gets half a
  unit a lap, the resolution of a count: one leaked object in two laps.
  The kernel heap's lap floor is the exception that sets the rule: an 8-lap
  proxy fits six floors on the tail of a slow rise, so the fit read 3794 a
  lap at first and 5400 to 9500 a lap in later runs (the suite grew), and the
  floors scatter by 10 KB or more (the suite-boundary values by 20 to 90 KB),
  which six points cannot average out. A 16-lap run on the same build, floors
  6.90 to 6.94 MB, was flat from lap 8 on (+699 a lap over the whole run), so
  the rise levelled off there; what holds the bytes is not attributed. The
  limit is twice the largest proxy reading. It is a loose check at that
  cadence: a steady 10 KB a lap passes the proxy, and a sustained leak is
  bounded by the series' band (a ramp from the median of about 58000 a hour
  reaches the band's edge in 24 hours) and its 410000 a hour trend tolerance.
- **Lap ends.** The table uses twice the largest lap-to-lap step in the
  historical soak measurements, rounded up to two significant figures. In a later
  50-lap four-hart measurement (build 1, listed under Development Builds in docs/rt-budgets.md), the environment tests alone kept
  81,400 user-heap bytes each lap after the first. Of these, 81,296 were
  outgrown vectors that libc retires to preserve readers. The fixture also
  copied the caller's environment each time. These cases now run in a child
  and pass their assertion counts back to the workload.
  VFS grew by 6,224 to 6,480 bytes a lap, including three dispatch contexts
  lost at thread exit. One poll-service-fault worker and two lost-reply workers
  use the same server routine. It now frees its dispatch context on exit or
  cancellation. The NULL-destructor fixture releases its pthread key after joining.
  On the RV64 test image, the affected suites retained 464 user-heap bytes per
  warmed lap in a ten-lap focused run. The single-hart full workload grew
  by 3,248 bytes from lap 3 (21,856 live bytes) to lap 10 (25,104).
  Each of the seven steps added 464 bytes. This run recorded 26 assertion failures
  across ten laps. In the four-hart full workload, laps 3 through 7 each ended
  464 bytes above the preceding lap. The guest crashed at `ipc/event.c:274`
  during lap 8, and the runner timed out afterward.
  A separate four-hart full-suite campaign ran on build 10.
  From lap 3 to lap 10, live heap grew from 21,856 to 25,112 bytes
  (3,256 bytes). The allowance is 4 KB of live-heap growth over that
  interval. Laps 4 through 9 grew by 464 bytes each. Lap 10 grew by 472 bytes.
  Its VFS end sample showed an 88-byte increase across the suite, 8 above
  the usual 80. The extra allocation site is unknown. The first ten laps
  recorded 21 failed assertions. In the same guest, each of laps 11 through
  65 added 464 bytes, bringing live heap to 50,632 bytes. A separate
  four-hart run on build 5 retained 3,248 bytes from lap 3 to lap 10,
  with seven equal 464-byte steps. The 4 KB tolerance applies to that
  lap 3–10 interval. On clean main 137a2682, the same four-hart
  workload grew by 616,184 bytes over that interval, from 284,552 to
  900,736. Comparing suite-end measurements with build 5 attributes
  569,800 bytes of the difference to env and 43,136 to VFS.
  Over the longer baseline on 137a2682, live heap grew by 4,313,568 bytes
  from the end of lap 1 to the end of lap 50. The env suite accounted for
  3,988,600 bytes and VFS for 305,936. Over the same interval, system-wide
  free memory fell by 6,676,480 bytes. Roottask heap usage held at 524,288
  bytes at every lap end.
  Libc tracks the requested length of each string for reuse by `setenv`;
  the heap gauge counts the usable payload of the allocator bucket. Repeatedly
  lengthening or unsetting a variable retains the superseded strings.
  The time suite's five growing `TZ` strings account for 248 bytes
  (24 + 4 × 56), and strftime's two `TZ` strings account for 112 bytes.
  Getopt's `POSIXLY_CORRECT` costs 24 bytes. In VFS, the login fixture's
  `LOGNAME` costs 24 bytes and the spawn-search fixture's three `PATH`
  allocations cost 8 + 24 + 24 bytes. The isolated environment tests retained
  zero bytes in the parent. The printf suite stopped growing after lap 2 in
  the historical full-suite run.
  Physical memory also covered six two-page guard allocations a lap, outside
  malloc's counters. The fixtures now share a single pair. The original
  soak's final census after workload exit was within nine pages of its first
  after accounting for the 2,252,800 bytes of reusable loader contexts.
- **Loader contexts.** In each of the 8 laps the loader-share window held
  exactly 26 failures, and there were none outside it (`roottask.
  loader_context_failures` counts each one; the rate-limited `spawn: no loader
  context` lines gave only a lower bound). The checker also allows none of
  `nomem:`, `OCB limit reached` or `fpu_souls exhausted`.

What a week-long run must re-derive: the trend tolerances from a day of
samples, since a 25-minute fit is far looser than a day's; the window and
per-lap limits at the day-long run's own cadence, over hundreds of laps rather
than eight; and the lap-end limits. The env suite's 88 KB a lap is about 30 MB
over a day of laps in the workload process, which a day-long run must still
have room for.

Known and open: in lap 6 of the measurement soak `soul.connect.used` rose by
one for good during the vfs suite, between its start and the `native combine`
cases (exec, descriptor and fcntl cases among them). The leak check failed
that lap and the two after it. No other soak, 8-lap or longer, has shown it.
Its cause is open.

#### Unresolved sparse-proxy trend failure

A later set of three integrated-draft eight-lap, minute-census proxies used
the same recorded kernel and configuration (complete source identity was not retained). All had zero deadline misses, but the first
failed the unchanged checker on four two-sided whole-run trend limits; the
other two passed. The first run's 13 post-warm-up samples produced:

| Series | Fitted slope / hour | Absolute limit / hour |
| --- | ---: | ---: |
| `soul.connect.used` | -25.3 | 24 |
| `soul.channel.used` | -18.6 | 10 |
| `soul.process.used` | -12.7 | 10 |
| `proc.count` | -13.5 | 9.2 |

The cause remains unresolved. A one-second-census eight-lap run on the retained
source, kernel and configuration passed the full checker. Offline one-minute
replays at 60 correlated one-second offsets exceeded the respective four
limits at 13, 1, 24 and 28 offsets in either direction; negative exceedances
numbered 6, 1, 14 and 15. No single offset exceeded all four limits, so the
replay did not reproduce the four-way negative failure. These are sensitivity
observations, not independent trials, full checker verdicts or proof that
sampling phase caused the first run's failure. The dense observation
also adds work: its census reads totaled 18.509 s plus 19.700 s nominal drain,
versus 0.368–0.446 s of reads plus 0.380 s nominal drain per sparse run.
The dense run used a repacked initramfs. The sparse runs' earlier archives were
overwritten, so identical content cannot be proved.

A separate one-lap diagnostic deliberately held ten requests and recorded
system-wide connect/channel/process/proc counts of 13/17/12/11 before the
hold, 33/28/22/21 during it and 13/17/12/11 afterwards. Its strict anchor
checker was inconclusive; a separate post-hoc check reported these values.
The hold and the walks perturb the workload, and the walks are not atomic.
They demonstrate a possible transient, not the phase or process identities in
the earlier sparse census.
The first sparse run's negative trends may reflect sampling of transient
activity, delayed or persistent resource changes, or differences in
calibration, clock or workload;
the retained evidence does not distinguish these explanations. Neither the
dense pass nor the forced fixture reverses the sparse failure. Keep the existing
limits and checker verdict; do not interpret this account as a passing gate.
The logs behind this account are temporary host files, not repository fixtures.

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
