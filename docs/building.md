# Building, Running, and CI

## Prerequisites

- A RISC-V bare-metal cross toolchain, default `riscv-none-elf-` (xPack or
  equivalent); override with `make CROSS_COMPILE=foo-`.
- `lld` for shared-object links (`libc.so`, `ld-rtmux.so`), because xPack
  binutils ships `--disable-shared`; override `LDSHARED` for another linker.
  `libc.so` is linked with `-Bsymbolic-non-weak-functions` when the linker lists
  that option in its `--help` (lld does, GNU ld does not). Without it `libc.so`
  still works, but the dynamic linker looks up libc's calls to its own functions
  in every spawn, a program that replaces one replaces it for libc too, and
  `make check-libc-abi` and the `malloc-stats` suite fail.
- `qemu-system-riscv64` and OpenSBI firmware (`scripts/emu.sh` uses a system
  copy when present, otherwise QEMU's built-in one).
- `git` and `python3`. Kconfiglib is cloned on demand into `tools/kconfig/`.
- `zic`, the time zone compiler (`libc-bin` on Debian/Ubuntu, in the base
  system on macOS; override with `ZIC=`). `scripts/gen-zoneinfo.sh` compiles
  the pinned zone files into the image's `/usr/share/zoneinfo`, and
  `scripts/emu.sh` stops when it is missing.
- For the LKL servers: a `riscv64-linux-gnu-` cross toolchain (to build the
  archive from `lkl/linux`) and `e2fsprogs`.

## Build commands

```bash
make defconfig           # First time only: apply configs/defconfig
make                     # kernel + roottask + libc + userland + initramfs.cpio
make -Bj                 # Forced rebuild (only after a toolchain or flag change)
make startup             # Kernel binary only
make initramfs           # Repack initramfs.cpio after userland/lib/servers edits
make menuconfig          # Kconfig front end
make qemu                # Build and boot in QEMU
make clean | distclean   # distclean also removes build/images/nvme.img
V=1 make ...             # Verbose output
```

Changes under `userland/`, `lib/`, or `servers/` are not visible until
`make initramfs`. All products land under `build/` (override with `OUT=`).

## POSIX conformance profiles

The profile selects which POSIX option macros the public headers and `sysconf()`
advertise. Apply a profile with its config fragment:

```bash
DEFCONFIG=configs/profile-minimal.config make defconfig && make -Bj
```

| Profile | Fragment | Scope |
|---------|----------|-------|
| `minimal` | `configs/profile-minimal.config` | PSE51 mandatory realtime |
| `realtime` | `configs/profile-realtime.config` | PSE52 filesystem + PSE53 process |
| `lkl` | `configs/profile-lkl.config` | Measured floor needed by the LKL servers |
| `full` (default) | `configs/profile-full.config` | Every advertised option |

`minimal` is a subset of `realtime` and `lkl`; both are subsets of `full`;
`realtime` and `lkl` are incomparable. `scripts/posix_profile.py` is the
registry. See the [POSIX compliance matrix](https://rtmux.github.io/rtmux/posix-compliance.html) and
[posix-capability-boundary.md](posix-capability-boundary.md).

## LKL servers

`CONFIG_LKL_SERVERS=y` (only valid with the `lkl` or `full` profile) builds
`lkl-fsd` and `lkl-netd`. The RV64 archives come either from a prebuilt tarball
(`scripts/build-lkl-rv64.sh --extract`) or from source:

```bash
make LKL_SRC=/abs/path/to/lkl-tree CONFIG_LKL_SERVERS=y
```

See [lkl-domain.md](lkl-domain.md) for the archive build and personalities.

## Running in QEMU

```bash
./scripts/emu.sh                 # 1 CPU
./scripts/emu.sh -v | -vv        # DEBUG / TRACE verbosity
./scripts/emu.sh -gdb            # wait for GDB on :1234
./scripts/emu.sh -mainfs=/dev/X  # override the /usr backing device
CPUS=8 ./scripts/emu.sh          # SMP
```

The script runs the virt machine with 256 MB RAM, the initramfs as initrd, and
auto-creates `build/images/nvme.img` (192 MiB, 8 GPT partitions, p8 = `/usr`
romfs). On a normal boot init mounts /usr, starts the pipe service, then runs
/usr/sbin/sysinit/level1.sh from the disk. Getty accepts logins on the
/dev/text console it inherits, taking it from init's session. The accounts are
`root`/`RTMux` and `rtmuxuser`/`rtmux`.

Use `EMU_EXTRA_CMDLINE="-T -R1M,128M" ./scripts/emu.sh` to reserve 1 MiB
at the highest available 128 MiB boundary; `EMU_EXTRA_CMDLINE` replaces
the default `-T` (auto-trace), so name it to keep it. The startup option
is `-Rsize[,alignment]`. Both arguments take byte counts or a binary K,
M or G suffix in either case; a leading `0` is octal and `0x` hexadecimal.
Anything else, such as `-R1.5G` or `-R08M`, stops startup with a diagnostic.
A size of zero skips the reservation.
Otherwise, startup rounds the size up to a whole page. Omitted or zero
alignment uses page alignment. An explicit nonzero alignment must be a
power of two. Startup raises a valid sub-page alignment to one page. It
stops with a diagnostic if suffix scaling overflows or no aligned span
fits. When `-R` is repeated, the last size applies, and an `-R` without
an alignment keeps the alignment an earlier one gave.

## /usr without NVMe

A board with no NVMe can carry `/usr` in the initramfs instead.
`CONFIG_USR_IN_INITRAMFS=y` builds the same tree with `scripts/mkusr.sh` into a
`CONFIG_USR_ROMFS_SIZE` MiB image and adds it to the archive as `/usr.romfs`,
which init then mounts unless the kernel command line carries `mainfs=`. Only
root may read `/usr.romfs`, since it holds the password hashes. The
build then needs `zic` too. Set the option with `make menuconfig`, or from a
script; `emu.sh` always passes `mainfs=`, so name the image there:

```bash
python3 tools/kconfig/setconfig.py --kconfig Kconfig USR_IN_INITRAMFS=y
make -j
./scripts/emu.sh -mainfs=/usr.romfs
```

## Build output

```
build/arch/riscv/rtmux-kernel          Kernel (ELF, static)
build/servers/roottask/roottask        Process/memory/path manager
build/lib/libc/libc.so                 C library
build/lib/ldso/ld-rtmux.so             Runtime linker
build/servers/{pci,logger}/            PCIe server, system logger
build/userland/toolbox                 toolbox applets
build/userland/{dev-*,romfs,pipe}/     Drivers and I/O services
build/tests/userland/syscall_testing   Conformance suite
build/initramfs.cpio                   Initramfs mounted at /
build/images/nvme.img                  NVMe backing image
```

The ELFs above keep their debug data. The copies in `build/initramfs/`, which
are packed into `initramfs.cpio`, do not: the archive stays in RAM for good.
Give gdb and `addr2line` the file listed above, not the staged copy; the
addresses are the same:

```bash
riscv-none-elf-addr2line -f -e build/servers/roottask/roottask 0x<pc>
```

## Build system

Per-component Makefiles, every output under `$(OUT)`:

- `Makefile` (top level) drives `arch/riscv`, `servers/*`, `lib/*`, `userland`.
- `kernel/objects.mk` lists kernel sources; add new kernel `.c` files there.
- `mk/toolchain.mk` selects the arch, toolchain, and flags; `mk/kconfig.mk`
  handles Kconfig and `autoconf.h`; `mk/recurse.mk` provides jobserver-friendly
  recursive targets; `mk/def.mk` is a stable include shim.
- `-ffixed-tp` applies to the kernel only (kernel `tp` = per-CPU pointer;
  userland `tp` = TLS).

## Verification

`make check` runs the static gates, boots RTMux, and runs the conformance
suites. Narrower entry points: `make check-rt`, `make check-formal`,
`make check-lkl`, `make check-lkl-qemu`, `make check-lkl-differential`,
`make posix-profile-boot-probe`, `make lkl-profile-smoke`. `make check-reply-claim`
runs the focused debug-inject claim and rejected-arm cases on four harts by default;
it requires every case to pass and fails on a skip. `make check-debug-inject`
boots `scripts/qemu-regress.sh --mode debug-inject` on a `CONFIG_DEBUG_INJECT`
kernel with four harts and runs the suite's fault-injection stages in order. It
stops at the first stage that fails and names it in the verdict. The
`runtime (debug-inject)` CI leg runs it and blocks a merge. The testing entry
points are `tests/userland/syscall_testing` (boot and exec it) and
`scripts/qemu-regress.sh --mode <mode>`.

To observe shutdown after the syscall suite, run the diagnostic harness
with periodic dumps enabled.

```bash
GDB=riscv-none-elf-gdb-py3 QEMU_REGRESS_DUMP_EVERY=60 \
  scripts/qemu-regress.sh --mode syscall-testing --timeout 900 \
  --gdb-on-timeout --keep-logs
```

Init prints the suite verdict before starting shutdown. The harness keeps
collecting dumps through that interval and uses Python 3 to query QEMU's
monitor for the shutdown state. The host log records the observation.

QEMU gates take their per-boot limit from `QEMU_BOOT_TIMEOUT`,
`QEMU_SMP_TIMEOUT`, `QEMU_SYSCALL_TIMEOUT` and the other `*_TIMEOUT` make
variables, or from fixed `mode:timeout` pairs. On a loaded host, set
`RTMUX_TIMEOUT_SCALE` (an integer or decimal >= 1, default 1) in the
environment rather than raising each one: `scripts/qemu-regress.sh` multiplies
whatever `--timeout` it resolves, rounding up, along with its grace after the
pass marker and its gdb dump bound, and logs the effective timeout when the
scale is not 1. `scripts/vi-test.py` scales its waits for output the same way.
Measured latencies, such as the 100 ms Ctrl-C bound in
`make check-serial-priority`, are not scaled. A malformed value fails the run.

### Board test list

`scripts/board-check.sh duo <tty>` judges a `syscall-testing` run on a board
against the cases that pass in QEMU with the board's config. In
`build/board/<b>/`, with `<b>` for the board, it reads `qemu-tests.txt`: one
`#` header line, then one case per line. `make clean` removes that directory.

To make the list, build the board's config, run the suite in QEMU with the
board's RAM limit and `/usr` from the romfs in the initramfs, as on the board,
and keep the log. QEMU cannot boot `CONFIG_THEAD_MAE=y` (see
[Milk-V Duo](milkv-duo.md)), so the Duo's list comes from
`configs/milkv-duo.config` without it. The suite takes longer than the default
timeout. Then write the header, naming the build and the command, and every
`PASS` name in the log, repeats included. Remove control characters first: the
`tcflow` case sends `^S^Q` in front of its `PASS` line. Write it only if the run
passed: a list from a failed or timed-out run has only the cases that ran before
it stopped, and the board check would judge only those. For the same reason,
the commands below replace the list only if every step succeeded and it has as
many cases as the `passed` count on the suite's one `=== Results:` line, at
least one: other console output can split a `PASS` line, which would drop that
case. They read the log where `scripts/qemu-regress.sh` writes it: in
`QEMU_REGRESS_LOG_DIR` if set.

```bash
(
set -o pipefail
list=build/board/duo/qemu-tests.txt
log=${QEMU_REGRESS_LOG_DIR:-build/lkl-logs}/syscall-testing-1.log
rev=$(git rev-parse --short HEAD) &&
mkdir -p build/board/duo &&
grep -v '^CONFIG_THEAD_MAE=' configs/milkv-duo.config > build/board/duo/qemu.config &&
DEFCONFIG=build/board/duo/qemu.config make defconfig && make &&
scripts/qemu-regress.sh --mode syscall-testing --keep-logs --timeout 900 \
    -mainfs=/usr.romfs --limit-ram=160M &&
{
    echo "# build/board/duo/qemu.config, rtmux $rev;" \
        "scripts/qemu-regress.sh --mode syscall-testing --keep-logs --timeout 900" \
        "-mainfs=/usr.romfs --limit-ram=160M"
    LC_ALL=C tr -d '\000-\011\013-\037\177' < "$log" |
        LC_ALL=C sed -n 's/^  PASS  //p'
} > "$list.new" &&
want=$(LC_ALL=C tr -d '\000-\011\013-\037\177' < "$log" |
    LC_ALL=C sed -n 's/^=== Results: [0-9]* tests, \([0-9]*\) passed.*/\1/p') &&
[ "$want" -gt 0 ] && [ "$(sed 1d "$list.new" | wc -l)" -eq "$want" ] &&
mv "$list.new" "$list"
)
```

Boot the board with `rtmux.run=syscall-testing` on the kernel command line, and
start the script before the power cycle, with no other program on the port. The
script stops at once if picocom or tio has the port open, as they hold a
flock(2) lock on it, but a program that takes none, such as minicom (UUCP lock
files) or `picocom --nolock`, would take part of the output unnoticed. The
script only reads, so the adapter's TX can stay unconnected:

```bash
scripts/board-check.sh duo /dev/ttyUSB0
```

On the Milk-V Duo the run takes under 5 minutes from power-on to the end of the
suite, within the default `--timeout` of 600 s; only the QEMU run above needs a
longer one.

It writes the console to `check.log` and one `PASS`, `FAIL` or `EXCLUDED` per
case to `summary.txt`, and exits 0 only if no case is `FAIL`. Names repeat, so
they are matched by count: a name listed twice needs two `PASS` lines. A `FAIL`
line counts against its case even if enough `PASS` lines are there too. A
`FAIL` line is the name, `: ` and a detail, and both may contain `: `, so more
than one listed name may fit it; the longest is taken, and such a line is
printed with every name that fits. Names not in the list are not considered, so
a failing unlisted case whose name extends a listed one counts against the
listed one. Each row of `docs/board-<b>-exclusions.md` turns one `FAIL` of its
case into `EXCLUDED`, and a `FAIL` line beyond the case's lines in the list uses
up a row. A row that no choice of name would use is printed, so that it can be
deleted. A case may have no more rows than lines in the list, so a row is left
unused only when its case passed; a case with more `FAIL` lines than that cannot
be excluded. Under each failed case the script prints its `FAIL`, `SKIP` and
`GAP` lines. The suite's own verdict also covers cases that are not in the list,
so it can differ. Without a verdict (no end of the suite in time, a suite that
started twice because the board rebooted, a serial error, a port another program
has locked, no list, an exclusion row for a case the list does not have, more
rows for a case than its lines in the list, a row after the end of the table,
such as one after a blank line, a `FAIL` line that more than one name fits when
the choice changes the exit status, so many such lines that the script cannot
try every choice, or a run with `rtmux.laps` set) the script exits 2 and leaves
no `summary.txt`.

### Freed-memory poisoning

`CONFIG_DEBUG_POISON_FREE=y` (development builds) fills each page-table page
that `cpu_pgdir_free` releases, and each thread object the thread reap frees
(`object_free` on `thread_souls`), with the byte `0x6b`, and holds the last
256 pages and 128 threads back from their allocators, still in the kernel's
direct map (`kernel/debug/poison-free.c`). A late use is then named rather than
landing on another owner's data:

- a pointer read from a freed thread is `0x6b6b6b6b6b6b6b6b`, a non-canonical
  address, so the fault report carries the poison;
- every software page-table walker (`sv39-lookup.h`) checks each entry it reads
  and crashes with `poison: page-table walk read freed table`; a hardware walk
  finds a leaf with reserved bits set and page-faults;
- a store into a held page or thread is reported, with its offset, when the
  object leaves the hold and is checked before it is really freed.

Limits: an object older than the hold is reused as usual, so a late use of it
reads its new owner's data and is not caught; a store is found only when its
object leaves the hold, and one that writes `0x6b` is missed; a root page keeps
its kernel half (L2 entries 256..511) so a hart still on that `satp` can take a
trap, and only its user half is poisoned. `mm_mdestroy` also poisons the
`address_t`, which goes back to the heap at once. The first address space
created runs a self-test: it builds a page table with level-zero tables from
both the kernel heap (`cpu_map_pages`) and `pa` (`cpu_pte_manipulate`), frees it
with `cpu_pgdir_free`, frees a thread soul with `object_free`, checks each is
poisoned and held, and prints `poison: self-test passed`. Put the option in
`.config` before `scripts/qemu-regress.sh`, whose variant kernels build from it.
The host test `sv39-poison-test` (`make host-tests`) checks the walker hook.

## Continuous integration

GitHub Actions workflows in `.github/workflows/`. Independent jobs run in
parallel, and a job that needs another (an LKL gate needs the built archives)
waits for it. Toolchains, apt packages, Kconfiglib, the opam switch, and the
built LKL archives are cached.

| Workflow | Covers |
|----------|--------|
| `build-rtmux.yml` | `static` host gates (run with `make -j`, including the advertised option surface of every POSIX profile); `formal` (CBMC, Spin, Z3); `litmus` (herd7); `host` tests (ThreadSanitizer required, see below); `runtime` QEMU gates, one leg each; a build and QEMU boot probe per POSIX profile |
| `build-lkl.yml` | RV64 `lkl-fsd`/`lkl-netd` archives built from `lkl/linux`; also reused by `lkl-qemu.yml` |
| `lkl-qemu.yml` | RTMux+LKL on QEMU, one leg per gate: containment and libc floor, smoke modes, differential oracles, traced latency windows, LKL profile boot |

The `host` job sets `RTMUX_REQUIRE_TSAN=1`, so the ThreadSanitizer checks that
`make host-tests` skips on a host without TSan fail there instead of skipping.

`make check-ci-coverage` fails when a test target in the Makefile is run by no
push or pull-request workflow and has no reasoned waiver in `scripts/check-ci-coverage.py`.
Only `make` commands in `run:` steps count, with matrix values and local actions
expanded; job ids and other workflow text do not. A target that only
non-blocking legs run (`continue-on-error`, or an `if:` condition) must be listed
in the script's `EXPERIMENTAL` table with the reason, and the entry must go once
a blocking leg runs it. The check reads the workflows with PyYAML
(`python3-yaml`).
