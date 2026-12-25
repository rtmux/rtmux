# Native RTMux on Arm64 QEMU virt

The virt target boots the RTMux kernel, EL0 roottask, native services and
interactive shell. It uses four Cortex-A53 CPUs, 256 MiB of RAM, GICv2,
PSCI over HVC and a PL011 console. No Linux kernel or LKL is required.

## Run

Install GNU Make, Python 3, git, cpio, Clang, LLD, LLVM and
`qemu-system-aarch64`. The build uses LLVM 18 when available.

```sh
make defconfig DEFCONFIG=configs/arm64_virt_defconfig
make -j8 qemu-arm64-virt OUT=build/virt
```

At the prompt, run `cat /sys/board` to see `qemu,virt`. Try `ps` and
`echo hello | cat`. Stop the emulator with Ctrl-C in the host terminal.
Use `make check-arm64-virt OUT=build/virt` for the automated shell checks.

## CI checks

```sh
make defconfig DEFCONFIG=configs/arm64_virt_coverage_defconfig
make -j8 check-arm64-virt OUT=build/virt-coverage
make check-arm64-virt-coverage OUT=build/virt-coverage
```

The coverage build uses 512 MiB for the 257-child waitpid test and enables
instrumentation and fault injection. The first
coverage boot runs the PL011 serial-unblock test with one host thread per
CPU. It checks that the replacement reader gets the injected byte. A fresh
boot verifies the instruction-count clock setting in `/sys/cmdline`, then
runs the shared syscall suite. PCI ownership requires a PCI server and
the two ext4 tests require an LKL mount.
The Pi 3 BCM2835 alarm tests require a device absent on virt.

## Machine layout

QEMU loads the raw kernel at `0x40080000`. The runner places the CPIO
archive at `0x44000000`, below the device tree halfway through RAM
(`0x48000000` with 256 MiB or `0x50000000` with 512 MiB). The board uses
fixed addresses for the GIC and PL011 and reads boot arguments from the
device tree. GICv3 and physical boards are outside this target.
