# RTMux on SpacemiT K3 Pico-ITX

The SpacemiT K3 Pico-ITX carries eight X100 application cores (hart IDs 0–7)
and eight A100 AI cores, 16 GiB of DRAM at `0x100000000`, and a 128 GB UFS
disk. Its interrupt controllers are an APLIC in MSI mode and per-hart IMSICs;
there is no PLIC. It boots from SPI NOR through the vendor FSBL, OpenSBI and
U-Boot. RTMux runs on one X100 hart and boots to a login prompt, with external
interrupts disabled (PB-INTC-ABSENT) and `/usr` served from memory instead of
NVMe.

## Platform dependencies

Measured on a board running the vendor firmware of Bianbu LXQt K3 v4.0.1
(2026-05-21).

| Dependency | On this board | platform |
|---|---|---|
| Firmware | FSBL (U-Boot SPL 2022.10) and OpenSBI 1.6 (`fw_dynamic`, SBI v2.0 with the debug console), from Bianbu LXQt K3 v4.0.1 | qemu-only PB-TIMER-SBI-SET |
| U-Boot and `booti` | U-Boot 2022.10, `Build: jenkins-BSP-build-bsp-deb-395`; its environment has `kernel_addr_r=0x140000000`, `ramdisk_addr_r=0x130000000` and `fdt_addr_r=0x138000000`; `booti` moves the Image to `0x102200000` (`CONFIG_KERNEL_LOAD_PA`) and puts the initramfs above 4 GiB; command line `-Dsbi -P1` from `bootargs` (no `mainfs=`), to which U-Boot appends `boot_mode=nor earlycon=sbi console=ttyS0,115200 loglevel=8 random.trust_bootloader=1 unaligned_scalar_speed=fast unaligned_vector_speed=fast`, ignored by RTMux | qemu-only PB-BOOT-HANDOFF, PB-CONSOLE-SBI, PB-INTC-ABSENT |
| Device tree | `k3-pico-itx.dtb` of Bianbu LXQt K3 v4.0.1 (`/spacemit/6.18.3-generic/` in its bootfs), SHA-256 `f8e7568f45c2a42d8f8cdb292c2d023bcb9940447c99498bd1f27cdbcda16478`; before `booti` the firmware copies OpenSBI's reserved ranges into it, sizes the memory node to the 16 GiB found (the file has 8 GiB) and numbers the A100 harts 8, 9 and 16–21 (the file has 8–15) | qemu-only PB-TIMER-RDTIME, PB-INTC-ABSENT |
| Timer | `rdtime` at 24 MHz (`timebase-frequency` 24000000); one-shot ticks through `stimecmp`, since every cpu node lists `sstc` (the boot log reads `init_qtime: timer=sstc`) | qemu-only PB-TIMER-RDTIME, PB-TIMER-SBI-SET |
| Interrupt controller | APLIC (`riscv,aplic`, MSI mode) and IMSICs (`riscv,imsics`), no PLIC; `CONFIG_MACHINE_SPACEMIT_K3` does not select `RISCV_PLIC`, so external interrupts stay off | qemu-only PB-INTC-ABSENT |
| RAM | `0x100000000`–`0x500000000` (16 GiB, `CONFIG_RAM_PA_START`/`CONFIG_RAM_PA_END`); the first 32 MiB hold 25 no-map ranges for OpenSBI, the RCPU, the mailbox and the display; RTMux allocates from the kernel image at `0x102200000` up, and its direct map covers the `memory` node from `0x100000000` without the no-map ranges | qemu-only PB-RAM-LAYOUT |
| Console | SBI debug console (`-Dsbi`) on UART0 (`/soc/serial@d4017000`), 115200 8N1; RTMux binds no UART driver, so `/dev/text` is the console | qemu-only PB-CONSOLE-SBI |

## Build and boot

```sh
DEFCONFIG=configs/spacemit-k3.config make defconfig && make
```

`configs/spacemit-k3.config` selects the machine, which sets the kernel load
address and RAM bounds above, and `CONFIG_USR_IN_INITRAMFS`: the board has no
NVMe, so `/usr` comes from `/usr.romfs` in the initramfs (see
[building](building.md)).

The board boots RTMux from RAM: U-Boot's fastboot takes the kernel, the
initramfs and the device tree from a host over the USB-C data port, and
nothing is written to the board's storage, so no other system on the board
is involved. The device tree is the vendor's (table above); take it from the
bootfs image of the Bianbu release:

```sh
debugfs -R 'dump /spacemit/6.18.3-generic/k3-pico-itx.dtb k3-pico-itx.dtb' bootfs.ext4
```

U-Boot's own device tree (`${fdtcontroladdr}`) does not replace it: it has
OpenSBI's reserved ranges but not the 17 no-map ranges of the RCPU, the
mailbox and the display.

On the serial console (UART0, 115200 8N1), press `s` while the board resets
to stop at the U-Boot prompt. Each file then goes to its load address in a
round of its own: `fastboot -l <address> usb 0` at the prompt, `fastboot
stage <file>` on the host, and Ctrl-C at the prompt to end fastboot.

```
fastboot -l ${fdt_addr_r} usb 0        # host: fastboot stage k3-pico-itx.dtb
fastboot -l ${ramdisk_addr_r} usb 0    # host: fastboot stage build/initramfs.cpio
setenv initrd_size ${filesize}
fastboot -l ${kernel_addr_r} usb 0     # host: fastboot stage build/arch/riscv/rtmux-kernel.bin
setenv bootargs -Dsbi -P1
booti ${kernel_addr_r} ${ramdisk_addr_r}:${initrd_size} ${fdt_addr_r}
```

fastboot sets `${filesize}` to the size it received, so `setenv
initrd_size` follows the initramfs round. U-Boot appends its own arguments
(`earlycon=sbi console=ttyS0,115200 ...`) to the command line; RTMux ignores
them. A good boot shows, among other lines:

```
Moving Image from 0x140000000 to 0x102200000, end=102291000
plic_init: the configured machine has no PLIC, external interrupts disabled
Mounting /usr.romfs on /usr...
login:
```

Log in as `root` (password `RTMux`) or `rtmuxuser` (`rtmux`).

The command line `-Dsbi -P1` puts the console on the SBI debug console and
runs one hart. It carries no `mainfs=`: without external interrupts there is
no NVMe (PB-INTC-ABSENT), so init mounts `/usr` from `/usr.romfs` in the
initramfs. To run the `syscall-testing` suite instead of stopping at the login
prompt, add `rtmux.run=syscall-testing` to the command line:

```
setenv bootargs -Dsbi -P1 rtmux.run=syscall-testing
```

The suite ends with `RTMux syscall-testing: PASS` or `FAIL`, then prints
`Shutting down...` and `RT   sync: start` and `done`, and asks the firmware to
shut down through SBI SRST. Nothing more follows: the console no longer
answers, so the next boot needs a power cycle.

### Manual steps

- U-Boot stops at its prompt only on `s` during the reset (`bootdelay` is 0
  and other keys do not count), sent by hand or by a program on the serial
  console. The commands above are not saved in the U-Boot environment, so a
  reset without them runs U-Boot's default `bootcmd`.
- fastboot needs the USB-C data port connected to the host, and the files
  are sent again on every boot.
- Leaving RTMux needs a power cycle. As root, `shutdown -r` prints
  `Rebooting...` and syncs the file systems, but the board does not reset;
  the same holds after a crash or hang.

## Limitations

- External interrupts are off (PB-INTC-ABSENT): devices that need one fail to
  attach, so there is no NVMe or `/dev/ser1` RX. APLIC and IMSIC support would
  lift this.
- No PCI: the kernel takes a node for a PCIe host only when its `compatible`
  has a string that starts with `pci-host-ecam` or `sifive,fu740-pcie`
  (`arch/riscv/startup/board.c`), and the K3's says `spacemit,k1-pcie`. No PCI
  bus is published, so `/dev/pci` does not appear. QEMU without a PLIC runs
  the PCI tests, so this is not the missing interrupts.
- One hart: the command line carries `-P1`. `CONFIG_PROCESSORS_MAX` (8) also
  parks the eight A100 cores, harts 8, 9 and 16–21.
- The UART is `spacemit,k1-uart` / `intel,xscale-uart` with `reg-shift = 2`,
  which `dev-serial-8250` does not bind.
- `/usr` is a read-only copy in RAM; changing it means rebuilding the
  initramfs.
- Init waits up to 10 s for `/dev/pci` before mounting `/usr`, then prints
  `WARNING: /dev/pci did not appear` and goes on without NVMe.
