# Platform Boundary Contracts

This file separates what RTMux assumes about the hardware platform from what
the QEMU `virt` test fixture happens to provide.  Budget rows in
`docs/rt-budgets.md` and claim rows in `docs/formal-claims.md` cite a row of
the table below through a `platform:` field, and the platform table of
`docs/spacemit-k3.md` through its `platform` column, so a reader can tell
whether a number or a claim rests on production silicon or on a permissive
emulator.

## Classes

| class | meaning |
| --- | --- |
| `production` | Exercised on real hardware (SiFive HiFive Unmatched, FU740) with the evidence named in the row. |
| `qemu-only` | Holds on QEMU/TCG; real hardware may differ or has not been shown to agree. |
| `fixture` | A test scaffold that does not model the production mechanism (for example a patched device tree whose emulated device enforces nothing). |

A class is `production` only when the evidence column names a hardware run.  The
checker enforces the shape of that statement only, and makes no trust or
security claim: a `production` row's evidence must contain a word naming the
hardware (Unmatched, FU740, board) and a documented file, and its gate must be a
real procedure naming a documented file (`none`, `TBD` and similar placeholders
are rejected).  A documented file is a regular file (not a directory) inside the
checkout, with no `..` component, reached without crossing a symbolic link.  Evidence that
mentions QEMU, TCG, emulation, simulation or synthetic data is rejected as an
obvious slip.  No wording can prove a hardware run took place, and prose that
denies one ("no run yet") is not detected; review of the cited file is what
decides whether a row is `production`.
README prose about a hardware run counts as evidence for the behavior it
describes and for nothing nearby.  Absence of a hardware artifact keeps a row
at `qemu-only`.

The `hardware gate` column names the script, run, or board procedure whose
result would let the row move to `production`, or `none` when no such gate
exists yet.  A gate only counts if it can produce hardware evidence: a script
that validates synthetic logs (`make check-fu740-smoke-scripts`, however it is
spelled or invoked) is a parser check, not a gate result.

## Citing a row

A budget block carries a field line, and a table row carries a cell, of the
form

```text
platform: <claim-class> PB-ID[, PB-ID...]
```

`claim-class` is `production`, `qemu-only`, or `fixture`, and states how the
row is to be read.  A claim-class of `production` is rejected by
`make check-platform-boundary-contracts` if any cited row is not class
`production`; a row with a hardware gate stays `qemu-only` until that gate has
produced hardware evidence.  Claim rows with no hardware dependence write
`platform: n/a` (formal claims only).  Every `rt-budget` block and every
formal-claim row must carry the field; `make check-rt-budgets` and
`make check-formal-claims` enforce presence and syntax, and the contract check
enforces that each id exists.

## Contracts

| id | assumption | class | evidence | hardware gate |
| --- | --- | --- | --- | --- |
| PB-TIMER-RDTIME | The timebase frequency comes from the device tree and `rdtime` (user-readable via `scounteren`) is a monotonic, cross-hart-consistent clock; latency rows are measured in this clock. | qemu-only | `arch/riscv/startup/init-cpu.c`, `arch/riscv/cpu-misc.c`; every `rt-budget` block names a QEMU/TCG target, where the timebase is host virtual time | `scripts/fu740-irqoff-budget.sh` (records `irqoff-timer` metadata on the board) |
| PB-TIMER-SBI-SET | A one-shot tick is armed with a `stimecmp` write when every cpu node lists `sstc` in `riscv,isa-extensions` or the `riscv,isa` string, and otherwise through the SBI `sbi_set_timer` call into the platform firmware. The kernel does not probe the write: the firmware must list `sstc` only for a hart where it enabled `menvcfg.STCE` (see `timer_use_sstc` in `docs/assumptions.md`), because an illegal instruction is not delegated to S-mode on every firmware. Expiry error is bounded by the timer hardware or firmware, not by RTMux. | qemu-only | `arch/riscv/startup/arch-init.c` (`init_qtime`); `sstc-absent` mode in `scripts/qemu-regress.sh` (QEMU with `-cpu rv64,sstc=off` and its DTB, which does not list `sstc`, checks the `timer=sbi` boot line and a boot to login) and the default modes, which boot with `timer=sstc` when the QEMU DTB lists it; `sstc-partial` mode (a DTB that lists `sstc` on hart 0 only) checks the same for a mixed tree; the `timer expiry error` blocks in `docs/rt-budgets.md` use QEMU's bundled OpenSBI | `scripts/fu740-irqoff-budget.sh` |
| PB-INTC-PLIC | External interrupts are claimed and completed through a PLIC whose S-mode context per hart is derived from the device tree. | qemu-only | `arch/riscv/plic.c`, `arch/riscv/startup/board.c`; the `hard-irq claim to ist dispatch` block is a QEMU goldfish-rtc alarm; the README reports an Unmatched boot but no interrupt-delivery or latency artifact | `scripts/fu740-gpio-latency.sh` (board runner plus logic analyzer) |
| PB-INTC-ABSENT | When the device tree describes no PLIC (for example an AIA APLIC + IMSIC platform), the kernel boots with external interrupts disabled: `SIE.SEIE` stays clear, no external vectors are registered, and an interrupt attach fails with `EINVAL`; an external interrupt taken anyway crashes in `plic_claim()`. `dev-nvme` gives up, so `/usr` is unavailable unless it comes from `USR_IN_INITRAMFS` with no `mainfs=` on the command line, and the serial drivers serve `/dev/ser1` with no RX; the interactive console (`/dev/text`, the SBI console) is not affected. A machine that does not select `RISCV_PLIC` (`MACHINE_SPACEMIT_K3`) takes this path even when a PLIC is present. | qemu-only | `arch/riscv/Kconfig`, `arch/riscv/plic.c`, `arch/riscv/cpu-misc.c`, `arch/riscv/startup/board.c`, `kernel/startup/init-intrinfo.c`; `no-plic` mode in `scripts/qemu-regress.sh` (QEMU `virt` with `aia=aplic-imsic`) checks the boot lines, the `EINVAL` attach and `/usr` being unavailable, and `no-plic-k3` does the same for a `MACHINE_SPACEMIT_K3` kernel with the K3 addresses on plain `virt`, which has a PLIC, with the initramfs above 4 GiB, and also checks `the configured machine has no PLIC`; with `aia=aplic-imsic` S-level IMSIC delivery is off at reset and SEIP never rises, so the mode sees `SIE.SEIE` only through `cpu_idle()`, which crashes the boot when the bit is set without a PLIC; `no-plic-seip` mode (`rtmux.inject=seip-no-plic` on a `CONFIG_DEBUG_INJECT` kernel: after the `cpu_idle()` check the last CPU enables its hart's S-level IMSIC interrupt file, sets identity 1 pending and sets `SIE.SEIE`) checks that the trap then crashes in `plic_claim()` with its own message instead of faulting on the missing PLIC; the `/dev/text` claim was verified by hand, not by the mode: `scripts/emu.sh` with `EMU_QEMU_MACHINE_OPTS=,aia=aplic-imsic`, then `echo rx-ok-$((6*7))` at the shell prints `rx-ok-42`; the `/dev/ser1` claim follows from the serial drivers returning from their IST when the attach fails (`serial_ist()` in `userland/dev-serial-common/serial.c`, shared by `dev-serial-8250` and `dev-serial-sifive`) | none |
| PB-TLB-SFENCE | Page-table changes are made visible with a local `sfence.vma` and a ticketed cross-hart shootdown; a missing flush is observable. | qemu-only | `arch/riscv/cpu-pte.c`, `arch/riscv/include/cpu-inline.h`; TCG does not model a stale TLB the way silicon does, so a missing flush is not demonstrated either way | none |
| PB-ICACHE-FENCEI | Code written by a loader becomes executable on every hart through a local `fence.i` plus an SBI remote `fence.i` (`cpu_icache_sync_all`) at the writable-to-executable transition. | production | `README.md` (Recent fixes): about 640 consecutive spawns clean on the Unmatched where the loop faulted every few runs; `arch/riscv/include/sbi.h`, `kernel/ext/as-memcpy.c` | FU740 spawn loop described in `README.md` (no checked-in script) |
| PB-DCACHE-MAINT | No data-cache maintenance (no Zicbom `cbo.*`) is issued anywhere; memory shared with a device is assumed coherent. | qemu-only | no `cbo.` instruction in the tree; QEMU has no data cache model | none |
| PB-DMA-COHERENT | Bus-master DMA (virtio queues, NVMe queues and PRPs) sees CPU stores after a `fence rw,rw`, and the CPU sees device stores, with no bounce or cache operation. | qemu-only | `userland/dev-nvme/nvme.h`, `servers/lkl/virtio.c`; exercised only against QEMU virtio and NVMe devices | none |
| PB-IOMMU-RISCV | A RISC-V IOMMU 1.0 (DDTP, Sv39x4 device contexts) fronts delegated DMA devices and enforces the programmed domain. | fixture | `internal/include/sys/riscv-iommu.h`, `tests/userland/rt-latency/lkl-iommu-probe.c`, `docs/lkl-domain.md`; the QEMU fixture is a patched device tree and its device does not enforce the domain for the live MMIO path; the FU740 has no IOMMU | none |
| PB-IOMMU-ABSENT | When a virtio-mmio IOMMU stream is described, the LKL net path refuses before posting RX descriptors or setting `DRIVER_OK` while domain enforcement is unavailable. | qemu-only | `lkl-netd-iommu-fail-closed` mode in `scripts/qemu-regress.sh`, `docs/lkl-domain.md` | none |
| PB-IOMMU-UNDESCRIBED | With no IOMMU stream described, the LKL net path proceeds without establishing a per-device DMA translation boundary; the device must be treated as trusted. | qemu-only | `virtio_mmio_require_iommu_domain` in `servers/lkl/virtio.c`, its caller in `servers/lkl/host.c`, `lkl-netd-http` mode in `scripts/qemu-regress.sh`, trusted-device policy in `docs/lkl-domain.md` | none |
| PB-MMIO-WIDTH | Device registers are accessed with `volatile` loads and stores at the register's native width and natural alignment; no sub-width or unaligned access is relied on. | qemu-only | `arch/riscv/plic.c`, the userland serial and NVMe drivers; QEMU devices accept mismatched widths that real SiFive peripherals may fault or ignore | none |
| PB-MMIO-ORDER | Most device paths rely on `volatile` and `fence rw,rw`; LKL virtio-net queue selection, publication, and notification use explicit memory and I/O fences. Other device-register ordering and posted-write completion remain unspecified. | qemu-only | `arch/riscv/include/cpu-inline.h`, `userland/dev-nvme/nvme.h`, `servers/lkl/virtio.c`, `servers/lkl/host.c`; TCG executes MMIO in program order, so a missing I/O fence is not observable | none |
| PB-BOOT-HANDOFF | The firmware enters the kernel image at `CONFIG_KERNEL_LOAD_PA` in S-mode with the boot hart's ID in `a0` and the device tree's address in `a1`, and `/chosen` names the initramfs with `linux,initrd-start` and `linux,initrd-end`, each read as 32 or 64 bits by its length. The image is linked for that address and is not relocated; startup compares the address it runs at with `CONFIG_KERNEL_LOAD_PA` before it reads the device tree and crashes, naming both, when they differ. | qemu-only | `arch/riscv/startup/head.S`, `arch/riscv/Makefile`, `arch/riscv/startup/board.c`, `check_load_pa()` in `arch/riscv/startup/entry.c`; `load-pa-mismatch` boots a kernel linked at `0x102200000` at `0x80200000` and requires that crash; every QEMU mode boots OpenSBI `fw_dynamic`, and most pass the initramfs with `-initrd`, which QEMU before 9.1 writes as 32-bit values; `no-plic-k3` in `scripts/qemu-regress.sh` boots a kernel linked at `0x102200000` and loads the initramfs at `0x200000000` with QEMU's generic loader and a DTB whose `/chosen` names it in 64-bit cells (`EMU_INITRD_ADDR` in `scripts/emu.sh`); checked by hand on the K3 board, not by a mode: it boots both through U-Boot `booti` (`docs/spacemit-k3.md`) | the K3 boot procedure in `docs/spacemit-k3.md` |
| PB-RAM-LAYOUT | RAM is what the device tree's `memory` node describes, and it must lie within `CONFIG_RAM_PA_START`..`CONFIG_RAM_PA_END`, which the kernel's stack checks assume: startup crashes when a bank, after `--limit-ram`, reaches past either bound, counting the lowest bank from the image up when the firmware keeps the RAM below it. RAM below the kernel image is left to the firmware; `/memreserve/` entries and the enabled `/reserved-memory` children that have a `reg` are kept from the allocator, and the `no-map` ones, at most `FDT_NOMAP_MAX` (64), are also left out of the kernel's mappings. A child given only by `size` and `alignment`, a dynamic reservation, is logged and not honored, so its region stays free RAM. | qemu-only | `arch/riscv/startup/board.c`, `arch/riscv/startup/mmu.c`, `arch/riscv/include/kern-va-range.h`, `kernel/include/startup-api.h`, `check_ram_bounds()` in `arch/riscv/startup/entry.c`; `ram-pa-end-low` boots a kernel whose `CONFIG_RAM_PA_END` lies inside QEMU's RAM and requires that crash; `fdt-reserved-memory` and `boot-reserve` check the reserved and no-map ranges, and `boot-guard-split` boots with 512 MiB; QEMU's `memory` node starts at `0x80000000`, also in `no-plic-k3`, whose kernel is linked at `0x102200000`; checked by hand on the K3 board, not by a mode: it boots with a `memory` node that starts at 4 GiB and 25 firmware no-map ranges (`docs/spacemit-k3.md`) | the K3 boot procedure in `docs/spacemit-k3.md` |
| PB-CONSOLE-SBI | With `-Dsbi`, kernel output and `/dev/text` output go through the SBI debug console (DBCN), and `/dev/text` input through the legacy SBI `console_getchar` call, so the firmware must keep that extension. No UART driver is needed to log in, and the firmware owns the UART. | qemu-only | `arch/riscv/include/sbi.h`, `kernel/printk/kprintf.c`, `servers/roottask/path/devtext.c`; every QEMU mode passes `-Dsbi` (`CMDLINE` in `scripts/emu.sh`), so its output goes through DBCN, and the `boot` mode reaches `login:` on `/dev/text`; input through `console_getchar` is checked by no mode, only by hand on the K3 board: it logs in through OpenSBI 1.6 (`docs/spacemit-k3.md`) | the K3 boot procedure in `docs/spacemit-k3.md` |
