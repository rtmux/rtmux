# RTMux on Milk-V Duo 256M

The Milk-V Duo 256M carries a Sophgo SG2002: one T-Head C906 application core
at 1 GHz (RV64GC plus T-Head's 0.7.1 vector extension), a second C906 running
the vendor RTOS, and 256 MiB of DRAM. It boots from an SD card through the
vendor FSBL, OpenSBI and U-Boot. RTMux runs on the application core and boots
to a login prompt, with `/usr` served from memory instead of NVMe.

## Requirements

Besides the normal RTMux build requirements (`docs/building.md`):

- `dtc`, `clang` and `ld.lld` to build OpenSBI. Upstream OpenSBI needs a
  PIE-capable linker, which the bare-metal GNU toolchain does not provide.
- Network access on the first run: `mksd.sh` clones OpenSBI v1.9 from
  `$OPENSBI_URL` (GitHub by default) into `build/milkv-duo/opensbi`.
- The official image, for example `milkv-duo256m-musl-riscv64-sd_v2.0.1.img`,
  for its `fip.bin`, and `mtools` to extract it (first step below).
- A 3.3 V USB-UART adapter.

## Build and boot

### Build and write the SD card

```sh
mcopy -i milkv-duo256m-musl-riscv64-sd_v2.0.1.img@@512 ::fip.bin vendor-fip.bin
DEFCONFIG=configs/milkv-duo.config make defconfig && make
scripts/milkv-duo/mksd.sh --vendor-fip vendor-fip.bin /run/media/$USER/boot
```

Change the image name and the mount point to yours. The first line takes the
vendor `fip.bin` out of the image's FAT partition, which starts at sector 1;
it is needed once, and a card written with the official image has the same
file. The last argument of `mksd.sh` is the mounted FAT partition of the card,
or any directory to copy from later. `mksd.sh` never touches block devices.
It writes:

| File | Content |
|---|---|
| `fip.bin` | vendor FSBL, RTOS and U-Boot, with OpenSBI replaced and U-Boot's `sdboot` patched (below) |
| `rtmux-kernel-<sum>.bin` | from the build directory; `<sum>` is the start of its SHA-256 |
| `initramfs-<sum>.cpio` | from the build directory, with `/usr` in it (below) |
| `uEnv.txt` | the kernel and initramfs to load, load addresses, and the RTMux command line `rtmux_args`, which is kept from a `uEnv.txt` already in the output directory (`--force-uenv` resets it) |

The new kernel and initramfs go onto the card next to the old ones, and a
single rename of `uEnv.txt` switches to them, so an update cut off partway
leaves the old pair booting. The old pair is removed afterwards. A leftover
`boot.sd` (the vendor Linux image) is harmless; the patched U-Boot no longer
reads it. Intermediate files go to `build/milkv-duo/`.

### Console and boot

UART0 is on pins 16 (TX, GP12) and 17 (RX, GP13), ground on pin 18, 115200 8N1.
Connect the adapter's TX only after the board is powered: driving the RX pin of
an unpowered board back-powers it and the console shows garbage.

On power-up U-Boot waits one second (press a key for the `soph#` prompt), loads
`uEnv.txt` and boots:

```
Boot command line: -Dsbi --limit-ram=160M
Board: Milk-V Duo256M
...
enable_mmu: Sv39 paging active
...
RT   bootimage: spawned /sbin/init (pid 2)
...
romfs: mounted romfs at /usr (dev=/usr.romfs)
Starting on-disk sysinit level 1.
login:
```

Log in as `root` (password `RTMux`) or `rtmuxuser` (`rtmux`).

### Run a test mode

To change the command line, edit `rtmux_args` in `uEnv.txt` on the card. A
test mode is selected with `rtmux.run=`, for example:

```
rtmux_args=-Dsbi --limit-ram=160M rtmux.run=syscall-testing
```

`mksd.sh` keeps the `rtmux_args` line it finds in the `uEnv.txt` of its output
directory, so the edit stays when that directory is the card itself. If you
run `mksd.sh` on another directory and copy the files to the card, edit
`uEnv.txt` in that directory before copying; otherwise the copy overwrites the
edit on the card. `--force-uenv` resets the line to `-Dsbi --limit-ram=160M`.

`syscall-testing` starts only after `/usr` is mounted, so about 10 s after
init starts (see Limitations). It ends with `RTMux syscall-testing: PASS` or
`RTMux syscall-testing: FAIL`, then init shuts the system down.

A power cycle alone runs the suite again, because `uEnv.txt` still selects
it. To get back to `login:`, move the card to the host and remove
`rtmux.run=syscall-testing` from `rtmux_args`, or rerun `mksd.sh` with
`--force-uenv`. If you use a separate output directory, do this there and copy
the files to the card again. Then boot the board (see Manual steps).

### Manual steps

- When writing the card directly, mount its FAT partition on the host before
  `mksd.sh` or an edit of `uEnv.txt`, and unmount it afterwards.
- Disconnect the UART adapter's TX before unplugging the board's USB power,
  whether to move the card or to boot again after a shutdown.
- With the card in the board, plug the USB power in, then connect the
  adapter's TX (see Console and boot).

## What `mksd.sh` changes in the firmware

- **OpenSBI 1.9 instead of the vendor 0.9.** RTMux prints through the SBI
  v2.0 debug console (DBCN, `-Dsbi`), which 0.9 lacks. The new OpenSBI embeds
  the DTB taken from the vendor one, with T-Head compatibles put first so that
  upstream drivers bind correctly: `sophgo,sg2002` on the root node,
  `thead,c900-clint` (no 64-bit MMIO) and `thead,c900-plic` (S-mode access
  delegation). The original strings stay after them for RTMux and U-Boot.
- **U-Boot reads `uEnv.txt`.** The vendor U-Boot is built without `saveenv`,
  so its environment cannot be changed persistently. `bootcmd` runs `sdboot`,
  which normally loads `boot.sd`; `mksd.sh` rewrites that default variable to

  ```
  fatload mmc 0 0x81000000 uEnv.txt && env import -t -r 0x81000000 ${filesize} && run uenvcmd
  ```

  so boot parameters live in a text file on the card.

`scripts/milkv-duo/fip.py parse <fip.bin>` checks every checksum in a fip.bin
and that its U-Boot decompresses to the end of the LZMA stream, and can
extract its sections.

## Board configuration

`configs/milkv-duo.config` sets two options; `mksd.sh` refuses a build without
them:

- `CONFIG_THEAD_MAE`: the firmware leaves MXSTATUS.MAEE on, so leaf PTEs must
  carry the T-Head memory type. Such a kernel does not boot where MAEE is
  clear, QEMU included.
- `CONFIG_USR_IN_INITRAMFS`: the board has no NVMe, so `/usr` comes from
  `/usr.romfs` in the initramfs (see [building](building.md)).

`mksd.sh` also refuses a `CONFIG_KERNEL_LOAD_PA` other than the default
`0x80200000`, where U-Boot's `booti` runs the kernel.

## Limitations

- `--limit-ram=160M` keeps RTMux below `0x8a000000`. The vendor DTB's
  `/reserved-memory` holds a 75 MiB ION pool without a fixed address, which
  RTMux does not reserve, and the framebuffer at `0x8b13e000`; the RTOS
  core's image at `0x8fe00000` is already outside the `memory` node. The
  initramfs is loaded at `0x88000000` and must end below the limit, so it can
  be at most 32 MiB.
- `/usr` is a read-only copy in RAM; changing it means rebuilding and rerunning
  `mksd.sh`.
- Init still probes for PCI and NVMe and waits about 10 s for `/dev/pci`
  before mounting `/usr`.
- The C906 memory-attribute path is only exercised on the board; QEMU does not
  implement MAEE.
- `PROT_NOCACHE` RAM stays cacheable, so a driver cannot use it for DMA yet.
