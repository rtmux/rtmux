# Status and Roadmap

Version 0.11. RTMux boots to a multi-user login on QEMU virt (up to 8 harts) and
on a SiFive HiFive Unmatched (FU740), where it sustains repeated process
spawn/exit. Claims about POSIX coverage, realtime budgets, and LKL behavior are
backed by generated evidence rather than this page:
[posix-compliance.md](posix-compliance.md), [rt-budgets.md](rt-budgets.md),
[lkl-domain.md](lkl-domain.md).

## What works

**Kernel**
- SMP boot via SBI HSM; no big kernel lock (fine-grained per-object locks).
- Synchronous IPC, channels and connections, capability table, RCU-sched.
- Process lifecycle across CPUs: spawn, run, exit, address-space teardown.
- POSIX signals delivered through notification-backed process control; every
  process has a system thread for notifications.
- Real pthread mutex/condvar/TLS via the RISC-V `tp` register.
- Runtime linker (`ld-rtmux.so`) that self-relocates with zero PLT imports.
- Kconfig-based configuration (`make menuconfig`).

**Userland and services**
- Multi-user login: toolbox `getty`/`login` with `crypt(3)` SHA-512 against
  `/etc/shadow`, uid/gid drop, and the shell from `/etc/passwd`. An account with
  an empty hash cannot log in, and is asked for a password like any other. Each
  login is a session of its own that holds the terminal until it ends
  ([architecture.md](architecture.md)).
- toolbox `sh` with scripts, builtins, redirection, pipelines, and
  `spawn`-based startup; dynamically linked applets (`ls`, `cat`, `ps`, `top`,
  `vi`, `mount`, `dmesg`, `shutdown`, `setconsole`, ...).
- Filesystem layout: cpio at `/`, `/usr` on NVMe partition 8 (`romfs`), `/etc`
  symlinked to `/usr/conf`, on-disk `levelN.sh` init stages, and a read-only
  `/sys` (`cmdline`, `version`, `board`).
- Path resolution through the full I/O-service protocol, including symlinks at
  the cpio layer.
- Drivers: interrupt-driven `dev-serial-8250` (QEMU), `dev-serial-sifive`
  (FU740 native UART), and `dev-nvme` with GPT. Both UART drivers provide
  canonical-mode line discipline and `tcsetattr`. `fsync()` on a `dev-nvme`
  node sends an NVMe FLUSH when the controller has a volatile write cache.
- Stay-resident I/O services (`dev-serial-8250`, `dev-nvme` call
  `rtmux_detach()` after initialization).
- `shutdown` powers off; `shutdown -r` reboots.

**Hardware**
- QEMU virt: SMP with interrupt-driven console.
- HiFive Unmatched: bare-metal shell on the native UART, NVMe + `romfs`, SMP
  spawn/exit loops.

## Open 1.0 criteria on hardware

These run on a board and have a QEMU proxy that CI runs; the board figure is the
release criterion.

- Crash storm on the HiFive Unmatched: `scripts/fu740-crash-storm.sh` (5000
  crashing children of five kinds; a 10 ms SCHED_FIFO 50 heartbeat never off the
  CPU for more than 100 ms). Proxy: `make check-crash-storm`, whose gap is not
  authoritative under TCG.
- Teardown interrupt-off span on the HiFive Unmatched:
  `scripts/fu740-irqoff-budget.sh`. Proxy: the teardown rows of `make
  check-rt-instr` (8 vs 512 processes within 1.2x).
- Worst-case lateness under abuse on the HiFive Unmatched: rt-abuse for at least
  1 000 000 periods, published with its conditions block. Proxy: `make
  check-rt-abuse` (10 000 periods against a 20 ms QEMU functional budget).
- Spawn TLB and I-cache broadcasts on the HiFive Unmatched: before and after
  counts and spawn time (QEMU: 20 to 1 remote shootdowns and 9 to 4 fence.i
  broadcasts per spawn, the 4 being 1 the load owes its start and 3 the child's
  own dynamic linker sends after it; `make check-spawn-storm` requires at most 1
  shootdown per load and exactly the 1 owed fence.i per storm load).
- Day-long soak: `.github/workflows/soak.yml` with `hours: 24` on the runner
  named by the `SOAK_RUNNER` variable (a hosted runner stops at 6 hours), a
  census every minute judged by `scripts/soak-check.py`; on the HiFive Unmatched,
  the soak's periodic-task lateness. Proxy: `make check-laps LAPS_MODE=soak
  LAPS=8` (about 31 minutes, 115 ms QEMU functional threshold, 0 misses).

## Roadmap

- Root-cause the kernel-to-kernel `MsgRead` `EFAULT` on slab-allocated kernel
  memory (same MMU-replication bug family as fixed cases on thread stacks).
- Writable `romfs` (mounts are read-only today).
- Read-only `ext4` driver so RTMux can read Linux-formatted partitions without
  `mkromfs`.
- `time()` via the Unmatched's DA9063 RTC.
- `utmp`/`wtmp`/`lastlog` on an in-memory `tmpfs` so sessions appear in `who(1)`
  and `last(1)`.
