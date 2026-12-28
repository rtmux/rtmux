# Native RTMux on QEMU Raspberry Pi 3B

The AArch64 port boots the RTMux kernel, its EL0 roottask, native libc and
ELF dynamic linker, logger, pipe service and interactive toolbox shell on QEMU
`raspi3b`. Four Cortex-A53 CPUs participate in the scheduler. The image contains
no Linux kernel, LKL, Linux rootfs, BusyBox or hypervisor.

## Build and run

Requirements: GNU Make, Python 3, git, cpio, LLVM/Clang/LLD 18, and
`qemu-system-aarch64` with `raspi3b`. No AArch64 cross sysroot is needed.
`make defconfig` fetches the repository's Kconfiglib dependency if absent.

```sh
make defconfig DEFCONFIG=configs/pi3_defconfig
make -j8 pi3 OUT=build/pi3
make qemu-pi3 OUT=build/pi3
```

The console reaches `RTMux Pi 3: native services ready` and a `#` prompt.
For example:

```sh
ls /
cat /sys/board
ps
echo hello | cat
/bin/pi3-runtime-test
/bin/sh /bin/toolbox-test
```

Use Ctrl-C in the host terminal to stop QEMU. `shutdown` currently parks the
guest CPUs; it does not power off the emulator. Exiting the shell starts a new
shell under init.

`LLVM_PREFIX=/path/to/llvm/bin/` selects another tool installation;
`QEMU_AARCH64=/path/to/qemu-system-aarch64` selects the emulator. Without an
override the build finds the directory of `clang-18`, or uses unversioned LLVM
tools on PATH. Use separate output directories when changing architecture,
for different configurations. Header and configuration dependencies trigger
rebuilds. Configuration and `include/arch` are
shared within a worktree; do not build two architectures concurrently there.

The equivalent emulator invocation is:

```sh
qemu-system-aarch64 -M raspi3b -display none -monitor none -serial stdio \
  -kernel build/pi3/arch/aarch64/rtmux-kernel.bin \
  -device loader,file=build/pi3/initramfs.cpio,addr=0x08000000
```

QEMU loads the raw kernel at physical `0x80000` and the CPIO archive at
`0x08000000`. The kernel records the archive's build-time size, so use the
kernel and archive from the same build. `make pi3` orders archive creation
before kernel linking. The ELF with debug symbols is alongside the raw image
as `rtmux-kernel`.

## Automated acceptance

```sh
make -j8 check-pi3 OUT=build/pi3
# Recheck already-built images without rebuilding:
python3 scripts/run-pi3.py --check --out build/pi3
```

The runner drives the actual serial shell, waits for each command's exit status,
and checks its output. A banner alone cannot pass. Evidence is saved to
`build/pi3/pi3-check/serial.log` and `results.json`; the latter records the
command, image hashes, elapsed time, individual checks and final status.

Coverage:

- Real kernel startup, EL0 roottask, four online CPUs and an interactive shell.
- CPIO root filesystem, board identity, process listing and shell status.
- Dynamically linked external programs, pipe IPC and timer-backed sleep.
- Native runtime test: setjmp/longjmp, monotonic time, pthread creation,
  CPU affinity on all four CPUs, FP/SIMD register preservation across SVC/yield
  and timer interrupts, libc TLS isolation, joining exited threads, repeated
  spawn/wait with distinct exit codes, process exit while a peer thread is
  reply-blocked on an UNBLOCK channel, fatal EL0 fault isolation and logger IPC.
- The repository's existing toolbox regression script (70 checks), unmodified. Pi3's CPIO
  includes the same two account records expected by that script. CPIO and romfs
  also carry the RISC-V development image's shadow fixture, with mode 0600:
  `root` / `RTMux` and `rtmuxuser` / `rtmux`. These are public development-image
  credentials. The interactive test enters the shared getty before login.
- Further shell commands after the tests, proving the guest remains usable.

## Shared RISC-V coverage

The native coverage image builds and runs the **same** `syscall_testing` sources
and assertion contracts as RISC-V. Architecture-specific assembly probes select
AArch64 register operations; block tests select real RAM block devices instead
of requiring an NVMe controller that the Pi3 machine does not provide.

```sh
make defconfig DEFCONFIG=configs/pi3_coverage_defconfig
make -j4 check-pi3-coverage OUT=build/pi3-coverage
make check-pi3-profiles OUT=build/pi3-coverage
```

Use a fresh output directory when changing profiles or configuration. The
coverage configuration enables instrumentation and allocation-failure injection,
uses all four Pi3 CPUs and 512 MiB of managed RAM, and keeps LKL servers off.
This gives the kernel heap room for all 257 children in the waitpid test.
The ordinary `pi3_defconfig` remains an uninstrumented 960 MiB configuration.
Do not run independent timing-sensitive QEMU suites concurrently on a busy
host: the suite includes bounded watchdog and CPU-time accuracy checks.

`check-pi3-coverage` runs three conformance boots with QEMU's instruction-count
clock, as RV64 uses for short CPU-time measurements. The second also runs the
suite from `/usr/bin/syscall_testing` on the native block filesystem. The
additional native probes run separately with one host thread per guest CPU.
The three trace consumers each run in a separate boot, matching RV64's boot
modes and isolating global trace class state. This does not test repeated trace
consumers in the same boot. Every command must return the expected exit status
and complete its required output. The runner
checks assertion counts, rejects unexpected SKIPs, and retains serial logs,
image/config hashes, injection handshakes and trace-class counts in JSON.

| RISC-V native contract | Pi3 coverage |
|---|---|
| Timers, synchronization, printf, setjmp, signals, notifications | Shared suite, including FP/SIMD state across scheduling and syscall entry |
| Capability gates, trace policy, invalid user pointers | Shared suite, same denial and fault contracts |
| VFS, POSIX options, resource gauges | Shared suite against CPIO, shmem, pipes, RAM block and native romfs |
| Block permissions, malformed reads, filesystem-backed executables | Real `/dev/ram0` and `/dev/ram1`; full suite also loaded from `/usr` |
| Fault recovery, loader negatives, allocation failure, POSIX cap boundary | Existing dedicated probes; injection is enabled and must execute |
| SMP lock ranks, RCU, revoke, preemption, IPC contention | Existing probes on four Cortex-A53 CPUs |
| RT latency, jitter, IPC roundtrip, priority inheritance/donation | Existing native probes, using CNTVCT as the timebase |
| Tickless idle, monotonic clock, RR fairness, sporadic budget, mutexes | Existing scheduling and timer probes |
| IRQ notification, one deliberately suppressed IRQ, IRQ-to-IST trace | Actual BCM2835 compare-3 interrupt, 100 notifications and 50 traced alarms |
| Kernel trace rings and per-syscall cost events | Shared tracelogger; verifies thread/IPC and kernel-call event classes |
| Serial cancellation and replacement read | Shared serial-service test using PL011 IRQ delivery and host-injected input; driver reap restores console polling |
| Memory admission under exhaustion | Existing ENOMEM/canary probe, followed by a working shell |
| Shell and toolbox | Existing shell POSIX script and 70-check toolbox script |
| Interactive terminal | Shared login, vi rendering/editing and shell job-control scenarios |
| POSIX profiles | `full`, `minimal`, `realtime`, and `lkl` option surfaces; Linux domains remain disabled in every image |
| Log-ring overflow | Separate 4 KiB ring image runs the shared `--sys-log-wrap` test, including full-ring reads, overwritten-window denial and rewind recovery |

The full SMP suite uses main's current tests, including `spawn_concurrent`.
The gate requires zero failures and gaps and checks every PASS record against
the summary. Both boards place all RAM below 4 GiB, so the two high-RAM
`/dev/mem` checks skip. The kernel image and process frame checks must pass.
The only other accepted skips are PCI ownership without `/dev/pci` and the
rename and vi-save cases without an LKL/ext4 mount. Names, reasons and
counts are checked. The `lkl` profile selects an API option surface and
keeps Linux services disabled.

Recheck existing images without rebuilding:

```sh
python3 scripts/check-pi3-coverage.py --out build/pi3-coverage --repeat 3
# Other profiles are built separately and the original .config is restored:
python3 scripts/check-pi3-profiles.py --out build/pi3-profile-matrix
# Compare equivalent successful RISC-V/Pi3 logs by assertion identity and count:
python3 scripts/compare-native-coverage.py riscv-serial.log pi3-serial.log \
  --out native-parity.json
# Use an ordinary, uninstrumented image for terminal rendering assertions:
RTMUX_TTY_PI3_OUT=build/pi3 python3 scripts/vi-test.py
RTMUX_TTY_PI3_OUT=build/pi3 python3 scripts/tty-jobctl-test.py
```

Coverage evidence is in `OUT/pi3-coverage/coverage.json` and
`OUT/pi3-coverage/boot-N/{serial.log,results.json}`. The profile target writes
`OUT/pi3-profiles/profiles.json` and a separate log/config/image tree per profile.
The CI workflow runs architecture diagnostics, shared ABI/kernel/driver/host
checks, the three-boot gate, the profile matrix, and interactive terminal tests.
Local execution is not a
claim that the remote GitHub workflow has run.

Test counts follow the checked-out main revision. Use the JSON and serial logs
from the current build as evidence; results from the original port do not
validate a rebased image.
The comparison normalizes the counts printed in the dup2 race label. It reports
the optional FDT check and the teardown-dependent post-reap open separately;
those observations are not claimed as identical coverage.

The separate [architecture diagnostic](pi3-bringup.md) still checks MMU
permissions, TLB remapping, timer routing, mailbox IPIs and fault handling with
a small static fixture. `make check-pi3-bringup` also requires a timer-disabled
negative image to fail at the expected stage. This diagnostic is separate from
the full native runtime acceptance above.

## Implementation

The kernel executes at `0xffffffc000080000` in EL1; userspace executes at EL0
with a separate TTBR0 page table. Startup handles QEMU's EL2 entry, creates the
high mapping, publishes the syspage, and releases secondary CPUs through the
Pi spin table. The BCM2836 local controller routes the architectural virtual
timer and mailbox-0 IPIs. PL011 supplies the boot console and the native
`dev-serial-pl011` user-space serial service. The BCM2835 peripheral controller routes timer compare-3 and
PL011 IRQs to CPU0, with masking, unmasking, notification and IST delivery.
Console polling yields to an attached PL011 IST and resumes after it detaches;
console buffer writes serialize kernel diagnostics with user output.

The syscall ABI passes six arguments in x0–x5, the call number in x8 and the
result in x0 through `svc #0`. Exception entry preserves x0–x30, SP, PC, PSTATE,
TLS, all 32 SIMD registers, FPSR and FPCR. Kernel C uses `-mgeneral-regs-only`.
Native libc startup, atomics, setjmp and the eager AArch64 dynamic relocator
complete the path from the kernel ELF loader to ordinary user programs.

QEMU direct boot supplies its command line through ATAGs. Startup retains it
in `/sys/cmdline`, including `rtmux.icount=` when the runner selects that clock.
`/sys/board` identifies this target as `qemu,raspi3b`, so shared tests distinguish
its host wall clock from a physical board's clock. `EMU_ICOUNT=<shift>` selects
the instruction-count clock for standalone runs; SMP probes use multithreaded
TCG independently of that setting.

The port uses main's shared thread-exit, scheduler, timer and connection-vector
implementations. AArch64 provides the same interrupt and lock primitives and
holds the per-CPU lock nesting depth during IRQ dispatch and idle selection,
so nested unlocks cannot enable interrupts before the handoff completes.
Page-table reclamation returns each page to its original allocator after an
inner-shareable TLB invalidation has completed.

The architectural timer uses the counter frequency reported by
`CNTFRQ_EL0`. As on RV64, the clock converts ticks to nanoseconds with
the shared timebase helpers and rounds deadlines up to whole ticks.
`timer_rate` reports the rounded resolution, so a fractional tick period
does not accumulate a rounding error on every tick.

The dynamic loader uses integer address arithmetic for objects with zero
relocation bias. The shared serial receive ring publishes bytes and consumed
slots with release/acquire ordering between the IST and dispatch thread.

## Scope and remaining limitations

This is a QEMU Pi 3B native runtime port. Physical Raspberry Pi boot has not
been validated. SD-card firmware/boot packaging and physical-board cache
maintenance are incomplete. In particular, instruction-cache invalidation
still needs range-aware data-cache cleaning to PoU (`dc cvau`, `dsb ish`)
before invalidating instructions. The loader must supply the written range;
cleaning may be skipped only when `CTR_EL0.IDC` permits it. QEMU does not
establish that ordering. There is no Pi SD, USB,
Ethernet or GPU driver in this port. CPIO is the read-only boot filesystem,
`/dev/shmem` provides native shared memory, and a RAM block service supplies the
read-only romfs mounted at `/usr`.

The shared suite exercises successful `exec()` image replacement, chained and
concurrent execs, descriptor handling, and pending signals across replacement.
This does not imply complete POSIX conformance or support for arbitrary
Linux/AArch64 binaries. NVMe/PCI, FU740 GPIO/IOMMU, eight-CPU scaling and
real-board latency guarantees are outside this target.

The RV64 instruction-count gate uses `rdinstret` and an exact RISC-V loop;
there is no AArch64 equivalent in this port. Native probes use CNTVCT for time,
not as a substitute for retired-instruction counts. Hardware debugger
breakpoints, complete ET_REL relocation support and PMU counters also remain
outside the verified coverage.

Libc's per-thread `errno`, RTMux TLS and pthread keys are covered.
Compiler-generated `__thread` / `_Thread_local` objects still need the ELF TLS
ABI and loader/thread integration: both targets share the global
`_ldso_tcb_ptr` in `lib/ldso/machine/tls.h`. This is not complete per-thread ELF
TLS, and passing the shared suite does not establish that support.

The later RT-kernel + Linux multikernel/virtio design is a separate milestone;
this configuration runs only RTMux.
