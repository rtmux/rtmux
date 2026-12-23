# Console event lines

The kernel and roottask report what happens on the console as text lines. A
gate, a soak run or an operator reading an archived log needs to find those
reports without guessing at free text. This page fixes their grammar and their
vocabulary. `scripts/rtmux-events.py` parses a log against it, and
`make check-event-contract` keeps it in step with the sources.

The trace ring (`docs/kstats.md`, `make check-trace-export`) is a separate,
binary channel and is not covered here.

## Line grammar

An event line is one line of console output:

```
[SOURCE] KIND[:] [word ...] [key=value ...] [TRAILER]
```

- **SOURCE.** Kernel and userland lines carry no prefix. A roottask line starts
  with its level prefix (`servers/roottask/sys/root-log.c`): `RT:E ` error,
  `RT:W ` warning, `RT   ` info, `RT:D ` debug, `RT:T ` trace. On a kernel
  with more than one hart a kernel write that starts a line starts it with
  `[T] `, the tag of the hart that printed it (`kernel/printk/kprintf.c`
  `cpu_tag`: `0`-`9`, `a`-`z`, `A`-`Z`, then `?`); a line with that prefix is a
  kernel line. The prefix opens a write, not each line of it: the later lines
  of a multi-line write, and the per-hart rows of a crash dump (written after
  `=== CRASH DUMP ===` under `--- cpu N (M bytes) ---`), carry none. The parser
  reads such a line as an unprefixed one, a kernel or userland kind.
- **KIND.** One or more words from the vocabulary below, followed by `:`, a
  space or the end of the line (`user fault: ...`, `stale pmem obp=...`). A kind
  is looked up per source: a roottask kind matches only a roottask line, and the
  longest kind that matches wins.
- **word.** A bare token, such as a flag or an argument printed by position
  (`liveness: pid 7 tid 2 ...`).
- **key=value.** `key` is lower case: a letter, then letters, digits or `_`. The
  value runs to the next space. A value is never re-encoded by the parser: it
  stays the string that was printed, so `addr=0000000000000001` and `fd=-1` keep
  their exact text.
- **TRAILER.** A rate-limited report (`KPRINTF_RATELIMITED`,
  `kernel/include/log.h`) ends with `(further reports rate-limited)` or
  `(N suppressed, M total)`. A line an emitter marks as cut short ends with
  ` [truncated]`. The kernel's `kprintf` and roottask's log cut an over-long
  line at their buffer without a mark today, so the parser cannot flag those.

Rules for an emitter:

- **One event per line.** A report that needs several lines is several events,
  or a diagnostic.
- **Absent fields are omitted, never zero-filled.** A field with no value for
  this event is left out of the line. One published kind predates the rule:
  `user fault` prints `addr=` and `ip=` as zero for a fault that names no
  address (a CPU-limit kill). It stays byte-identical, because archived logs
  and `fault-recovery` parse it.
- **Values hold no space and no `=`.** A value that could hold either is printed
  percent-encoded (`%20`, `%3d`). Values are printable ASCII.

## Encoding

A log is a byte stream. Lines end with LF; the serial console usually writes
CR LF, and a line ending is part of the line. The parser decodes bytes as UTF-8
and keeps any byte that is not valid UTF-8 as it is (Python's `surrogateescape`).
The NDJSON it prints is pure ASCII, with every other character escaped, so
`raw` writes back the original bytes exactly, line endings included.

## Parser output

`scripts/rtmux-events.py parse LOG` prints one NDJSON record per input line, in
order:

| key | present | value |
| --- | --- | --- |
| `line` | always | 1-based line number |
| `raw` | always | the line exactly as read, ending included |
| `kind` | always | the matched kind, or `null` for a line outside the vocabulary |
| `category`, `source` | matched lines | from the vocabulary row |
| `level` | roottask lines | `err`, `warn`, `info`, `dbg` or `trace` |
| `hart` | matched kernel lines with the hart prefix | the hart tag, as printed |
| `words` | when any | bare tokens, in order |
| `fields` | when any | `[key, value]` pairs, in order; a repeated key appears twice |
| `ratelimit` | rate-limited reports | `{"further": "true"}` or `{"suppressed": N, "total": M}`, as strings |
| `truncated` | truncated lines | `true` |

The parser invents nothing: a field that was not printed is absent, and a
line that matches no kind is counted as skipped, never guessed at.
`raw NDJSON` writes the `raw` values back. `summary LOG` prints the line count,
per-category and per-kind counts, and the skipped count.

## Categories

| category | covers |
| --- | --- |
| `task` | process and thread life: spawn, exit, teardown |
| `scheduler` | dispatch, interrupt-off spans |
| `ipc` | message transfer |
| `capability` | authority checks and denials |
| `fault` | faults, bad system calls, fatal kernel states |
| `watchdog` | liveness and stall reports |
| `recovery` | the action taken after a fault |
| `driver` | device servers |
| `loader` | images, the loader, version checks |
| `timer` | clocks and timeouts |
| `diagnostic` | bring-up and debug traces; not frozen |

## Events

Frozen and **append-only**: a row is never renamed or deleted, its category
never changes and its fields are never removed, so an archived log stays
parseable. New kinds and new fields are added. `tests/events/baseline.json`
records every published kind with its fields, and the gate checks the table and
the sources against it, since the table alone cannot show what it used to hold.

| kind | category | source | fields | emitted by |
| --- | --- | --- | --- | --- |
| `user fault` | fault | kernel | pid, tid, signo, code, fltno, addr, ip | `kernel/fault/core.c` `deliver_fault`, rate-limited |
| `ecall` | fault | kernel | sepc, tid, a0, a1, a2 | `arch/riscv/trap-handler.c`: an out-of-range system call (rate-limited), and the system-call trace |
| `XFER fault` | fault | kernel | cpu, sepc, stval, scause, flags, pid, tid | `arch/riscv/trap-handler.c`, a fault inside a message copy, rate-limited |
| `FATAL` | fault | kernel | a0, active, cpu, flags, new, pid, runcpu, sp, state, thp, tid, tp, type | kernel states that halt the system |
| `rt-heap` | fault | kernel | ctx, call, cpu, size, site | `kernel/object/rt-heap.c`, a kernel heap allocation on a trap, IPC, scheduler or timer path under `CONFIG_RT_HEAP_PROFILE` (printed on the next `/sys/kstats` read; the allocation number is a word) |
| `irqoff` | scheduler | kernel | cpu, count, max_ns, max_class, p99_ns, p99_class | `kernel/core/globals.c`, the interrupt-off span report |
| `irqclass` | scheduler | kernel | cpu, class, n, cmax_ns, cp99_ns | `kernel/core/globals.c`, the interrupt-off spans of one lock class: every eighth report, one hart in turn prints its three highest classes |
| `hartwatch` | watchdog | kernel | t, pid, tid | `kernel/debug/hartwatch.c`, a hart that stopped taking timer interrupts; hart and silence are words |
| `liveness` | watchdog | kernel | chid, obj | `kernel/debug/stall-detector.c`; pid, tid, state and duration are words |
| `pshut` | task | kernel | count, visited_avg, visited_max, unbind_avg_ns, unbind_max_ns, total_avg_ns, total_max_ns | `kernel/ext/process.c`, process shutdown cost |
| `fpu_souls exhausted` | task | kernel | pid, tid | `arch/riscv/trap-handler.c`, rate-limited |
| `version skew` | loader | roottask | kernel, roottask | `servers/roottask/sys/init.c` |
| `proc_exit` | task | roottask | pid, status | `servers/roottask/proc/exit.c`, trace level |
| `proc_terminate` | task | roottask | pid | `servers/roottask/proc/exit.c`, trace level |
| `SPAWN_EXEC` | task | roottask | pid, nd | `servers/roottask/proc/spawn.c`, trace level |
| `fault-event` | recovery | userland | event_id, severity, subject, cause, action, authority_delta | the fault fixtures of `tests/userland/main.c`; vocabulary in `docs/fault-recovery.md` |
| `critical-task` | scheduler | userland | phase, pid, priority, period_ns, periods, budget_ns, after_recovery, misses, max_ns, window_max_ns, mono_ns | `tests/userland/rt-abuse.c`, the periodic task of `rt-abuse`: `phase=start` before its first period, `phase=continuing` after its last; the same task in `tests/userland/soak.c` for a soak, which runs until told to stop and so prints no `periods` at its start and no `after_recovery` or `window_max_ns` at its end; `mono_ns` is printed only at the soak's end |
| `kernel-alive` | watchdog | userland | harts, answered, gauges | `tests/userland/rt-abuse.c`, after the abuse: every online hart ran a thread pinned to it, and the kernel object gauges settled |

## Diagnostics

Bring-up and debug lines of the event shape. They are listed so that a new one
is noticed and so the parser can name them, but they are not frozen: a row may
change or go with its code.

| kind | category | source | fields | emitted by |
| --- | --- | --- | --- | --- |
| `BAD set_active_thread` | diagnostic | kernel | cpu, thp | `kernel/core/globals.c` |
| `BUG` | diagnostic | kernel | prot | `arch/riscv/cpu-pte.c` |
| `busy-settle` | diagnostic | kernel | sampled, dispatched, preempt, settled, delay, tick | `kernel/debug/inject.c` |
| `cpu_map_pages` | diagnostic | kernel | va | `arch/riscv/cpu-pgtable.c` |
| `DIAG` | diagnostic | kernel | next-timer, now | `kernel/debug/inject.c` |
| `DIAG copier` | diagnostic | kernel | last, polls, taken | `kernel/debug/inject.c` |
| `DIAG hart` | diagnostic | kernel | kcall, phase | `kernel/debug/inject.c` |
| `elf64_dyn` | diagnostic | kernel | r_offset | `kernel/module/initramfs-elf.c` |
| `fdt` | diagnostic | kernel | status | `arch/riscv/startup/board.c` |
| `first-server post-load state invalid` | diagnostic | kernel | entry | `kernel/init/roottask.c`, through `crash_halt` |
| `force_ready BAD TYPE` | diagnostic | kernel | cpu, ra, state, thp | `kernel/sched/dispatch.c` |
| `in_kcall_dec UNDERFLOW` | diagnostic | kernel | caller, cpu | `kernel/core/globals.c` |
| `initramfs` | diagnostic | kernel | entry, sp | `kernel/module/initramfs-elf.c` |
| `INTR BUG` | diagnostic | kernel | cause, sp_entry, sp_now | `arch/riscv/trap-handler.c` |
| `lock_debug` | diagnostic | kernel | ra | `kernel/debug/lock-debug.c` |
| `PROP` | diagnostic | kernel | len, name | `arch/riscv/startup/board.c` |
| `XFER BUG` | diagnostic | kernel | scause | `arch/riscv/trap-handler.c` |
| `enable_mmu` | diagnostic | kernel | satp | `arch/riscv/startup/mmu.c` |
| `mm_init_mem` | diagnostic | kernel | size | `kernel/mm/core.c` |
| `pa_init` | diagnostic | kernel | last_paddr | `kernel/ext/pa.c` |
| `PCIe window` | diagnostic | kernel | cpu, flags, pci, size | `arch/riscv/startup/board.c` |
| `proc_exit` | diagnostic | kernel | pid | `kernel/ext/exit.c` |
| `riscv_map` | diagnostic | kernel | flags, pa, size, va | `arch/riscv/startup/mmu.c` |
| `roottask` | diagnostic | kernel | requested, configured, empty, size_mismatch | `kernel/thread/lifecycle.c`, a roottask pool thread refused for want of a stack (rate-limited) |
| `syspage` | diagnostic | kernel | cpupage, kern_cpupage, kern_syspage, size, total, user_cpupage, user_syspage, window | `kernel/startup/cpu-syspage-memory.c` |
| `walk_asinfo` | diagnostic | kernel | as, name, num, str | `kernel/lib/walk-asinfo.c` |
| `as_mmap ENTER` | diagnostic | roottask | boff, fd, flags, obp, pid, prot, sz, va | `servers/roottask/mem/as/mmap.c` |
| `bootimage` | diagnostic | roottask | errno | `servers/roottask/sys/bootimage-init.c` |
| `cpiofs` | diagnostic | roottask | tid | `servers/roottask/path/cpiofs.c` |
| `cpiofs_devctl` | diagnostic | roottask | pid | `servers/roottask/path/cpiofs.c` |
| `cpiofs_mmap` | diagnostic | roottask | coid, offset, pid, prot | `servers/roottask/path/cpiofs.c` |
| `cpiofs_open` | diagnostic | roottask | coid, pid | `servers/roottask/path/cpiofs.c` |
| `elf_load` | diagnostic | roottask | base_addr, base_reloc, errno, fd, got, interp, memsz, off, path, phentsz, phoff, start_ip, sz, vaddr | `servers/roottask/sys/loader-elf.c` |
| `get_fdinfo` | diagnostic | roottask | base, chid, coid, fd, max, nfds, pid | `servers/roottask/proc/spawn.c` |
| `hwres` | diagnostic | roottask | name, off, size | `servers/roottask/sys/hwres-seed.c` |
| `io_mmap` | diagnostic | roottask | coid, errno, fd | `servers/roottask/mem/vm-fd.c` |
| `loader_fd` | diagnostic | roottask | chid, coid, errno, fd, nd, pid | `servers/roottask/sys/proc-loader.c` |
| `mem_map_fd` | diagnostic | roottask | chid, coid, fd, nd, pid, scoid | `servers/roottask/mem/vm-fd.c` |
| `message_init` | diagnostic | roottask | channel_create, dispatch_create_channel, dpp | `servers/roottask/sys/message.c` |
| `pq_init_run` | diagnostic | roottask | errno, len | `servers/roottask/mem/mm-reference.c` |
| `proc_lock_owner_mark` | diagnostic | roottask | pid, ra | `servers/roottask/mem/vm-support.c` |
| `proc_mux_lock` | diagnostic | roottask | count, mux, owner, rc | `servers/roottask/sys/support.c` |
| `proc_readv` | diagnostic | roottask | errno, fd, nbytes, off | `servers/roottask/sys/proc-read.c` |
| `proc_spawn` | diagnostic | roottask | lcp, loader, pid | `servers/roottask/proc/spawn.c` |
| `proc_wait` | diagnostic | roottask | child, id, idtype, options, pid | `servers/roottask/proc/wait.c` |
| `proc_wait_check` | diagnostic | roottask | errno | `servers/roottask/proc/wait.c` |
| `stale pmem` | diagnostic | roottask | obp, pq, qpos, run | `servers/roottask/mem/mm-memobj.c` |
| `sync` | diagnostic | roottask | t | `servers/roottask/sys/sync.c` |
| `text_open` | diagnostic | roottask | errno | `servers/roottask/path/devtext.c` |
| `soak critical` | diagnostic | userland | t_ms, deadline_ns, worst_ns, periods | `tests/userland/soak.c`, a late episode; `deadline_ns` is the first late wake's scheduled monotonic deadline, not its actual wake time |
| `soak` | diagnostic | userland | mono_ns | `tests/userland/soak.c`, the census time origin |
| `lap` | diagnostic | userland | lap, suite, phase, mono_ns | `tests/userland/main.c`, the start and end timestamps of each suite in an all-suite lap; `leak-after-<suite>` brackets the subsequent observer's leak-settle sampling |
| `tracelogger` | diagnostic | userland | mono_ns, rdtime_before, rdtime_after, slow_ticks | `tests/userland/rt-latency/tracelogger.c`, the manual soak trace clock anchor and stop marker |

The `tracelogger` capture modes select linear buffer mode and clear the
global trace classes and kcall PID/TID filter before enabling the requested
classes. They cannot restore the previous settings. Registered event handlers
and the buffer overwrite policy are unchanged.

The regression helpers `tracelogger --leave-thread` and
`tracelogger --leave-kcall` leave THREAD and KCALLEXIT enabled, respectively,
for the next capture. Neither helper starts a capture. The regression
probe `irq-latency --check-empty` leaves the class mask untouched at startup
and waits for one RTC interrupt. It rejects any record other than a buffer
sequence record. The second IRQ run uses `--no-raw` to repeat the checks
without adding another set of samples to the latency report.

The four-hart `trace-switch` mode holds a worker in the nanosleep handler
while tracing kcall exits. It stops tracing, clears the ring and starts an
INT-only capture before releasing the worker. The IRQ probe checks that no
kcall exit reached the new capture. This mode needs debug injection and
runs separately from the IRQ latency measurement.

Use a single trace controller in a disposable guest. The trace API has no
controller ownership. If `SETLINEARMODE` fails, the capture retains the
buffer. On a later setup failure before tracing starts, the normal modes
attempt cleanup, while `soak-kcall` retains the buffer. If STOP or `munmap`
fails, cleanup skips `DEALLOCBUFFER`. The drain watchdog can also exit
before cleanup, so reboot the guest after a failed capture.

The optional `tracelogger 0 0 soak-kcall POLL_NS TICKS` mode is a manual
diagnostic for an instrumented one-hart guest. `TICKS` is the minimum kernel
call duration in decimal timebase ticks and `POLL_NS` is a decimal interval.
Start it before the soak and send SIGTERM only after the critical task exits.
A 20 ms `POLL_NS` was used in the diagnostic. It does not guarantee against
loss at another event rate. A clock-anchor failure after START attempts cleanup.
Its clock anchor and control-time records
can be read with
`scripts/soak-trace-correlate.py` alongside the soak's suite and episode lines.
The threshold filters records after they enter the kernel ring, so short calls
still consume ring capacity and tracing perturbs the guest. Kernel drop messages
are printed only when `kopt.loglevel > 2` and a later buffer emission occurs;
their absence does not prove there were no drops. A passing report does not
prove individual events were retained or that unreported calls did not cause a
delay. The normal soak workflow does not enable this tracer. The correlator
exits 1 for an incomplete capture it can report, and exits 2 for a malformed
or ambiguous clock record that prevents correlation.

## The gate

`make check-event-contract` (CI: the `static` job) runs
`scripts/rtmux-events.py check` and the parser tests in `tests/events/`, and
`scripts/rt-abuse-check-test.sh`, which holds the `rt-abuse` event story
checker to a captured log and to mutations of it that must fail:

- **Sources.** Every format printed in `kernel/` and `arch/riscv/` through
  `kprintf`, `kprintf_bounded`, `kprintf_emergency`,
  `KPRINTF_RATELIMITED`, `kprintf_rl_print`, `dbgprintf` or `crash_halt`, or in
  `servers/roottask/` through `root_err` .. `root_trace` or `root_crash`, or
  through any `#define NAME(fmt, ...)` that passes `[prefix] fmt` to one of
  them (`LOGF_E` adds `ERROR: `, `pr_alert` adds `ALERT: `), is read with its
  prefix. A variadic `#define NAME(...)` such as `crash()` is not followed. One that starts with a kind and has a
  `key=%` conversion must have a row here, and an Events row must list every
  field its formats print. A format that prints several lines is read line by
  line, its escapes decoded. The kind is the text before `:` when a `:` comes
  before the first conversion, else the leading words before the first
  conversion or `key=`. Comments are skipped, and a format that is not a string
  literal fails the gate, since it cannot be read; prototypes and the bodies of
  wrapper macros are the exception.
- **Baseline.** Every kind in `tests/events/baseline.json` must still have its
  Events row, category and fields, and a kernel or roottask kind must still be
  printed with each of those fields. The baseline also records each variant of a
  kind (one format line, named by its literal text with the fields and
  conversions taken out) and its fields: a published variant must still be
  printed with all of them, so dropping a field from one of several sites fails
  even while another site prints it. Rewording a variant's text retires it, and
  that fails too. An Events row, or a field of one, that is
  not in the baseline must be appended to it. A kind may name only one of the
  kernel and userland sources, which share the unprefixed console.
- **Limits.** The scan sees only the emitters named above and the wrappers it
  finds; a new print function must be added to `EMITTERS` in
  `scripts/rtmux-events.py`. A format that does not start with a letter
  (`"%s: key=%d"`) is not read as an event. Variadic `#define X(...)` wrappers
  (`crash()`) are not followed. Userland kinds (`fault-event`) are not scanned:
  their fields are held by the `fault-recovery` oracle in
  `scripts/qemu-regress.sh`.
- **Parser.** `tests/events/fault-recovery.log` is a `fault-recovery` boot log
  captured verbatim (the RTC boot-time line, which records the host clock, is
  left out). Its parse must round-trip through `raw` byte for byte and its
  summary must match `fault-recovery.summary`; `tests/events/edge.log` covers the
  trailers, the encoding cases, the hart prefix and the matching rules; negative cases add a kind
  with no row (directly, through a wrapper, after a spin budget, with positional
  arguments, on the second line of a format), add a field without its row or
  baseline entry, rename a baseline kind or field in the source and delete a
  baseline kind from the doc, and each must fail; calls inside comments and
  strings must be ignored, as must an emitter's name inside a format.
  `kprintf_raw` writes bytes already formatted, so a buffer passed to it is not
  a format; a string literal passed to it is refused, since its text would print
  without the gate reading it.
