#!/bin/sh
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
#
# Populate the FAT boot partition of a Milk-V Duo 256M SD card.
# See docs/milkv-duo.md.
set -eu

usage()
{
    [ "${1:-2}" = 0 ] || exec >&2
    cat <<EOF
usage: $0 --vendor-fip <fip.bin> [--build-dir <dir>] [--force-uenv] <out-dir>

  --vendor-fip   fip.bin from the official Milk-V Duo 256M image
  --build-dir    RTMux build directory (default: build)
  --force-uenv   reset rtmux_args instead of keeping the one in uEnv.txt
  <out-dir>      mounted FAT partition of the SD card, or any directory
EOF
    exit "${1:-2}"
}

OPENSBI_URL=${OPENSBI_URL:-https://github.com/riscv-software-src/opensbi.git}
OPENSBI_TAG=v1.9
KERNEL_ADDR=0x80200000
INITRD_ADDR=0x88000000
# --limit-ram=160M ends RTMux RAM at 0x8a000000.
INITRD_MAX=$((0x8a000000 - INITRD_ADDR))
UENV_ADDR=0x81000000

vendor_fip=
build_dir=build
force_uenv=0
out_dir=
while [ $# -gt 0 ]; do
    case $1 in
    --vendor-fip) [ $# -ge 2 ] || usage; vendor_fip=$2; shift 2 ;;
    --build-dir) [ $# -ge 2 ] || usage; build_dir=$2; shift 2 ;;
    --force-uenv) force_uenv=1; shift ;;
    -h | --help) usage 0 ;;
    -*) usage ;;
    *) [ -z "$out_dir" ] || usage; out_dir=$1; shift ;;
    esac
done
[ -n "$vendor_fip" ] && [ -n "$out_dir" ] || usage

die() { echo "mksd: $*" >&2; exit 1; }

[ -f "$vendor_fip" ] || die "$vendor_fip: not a file"
[ -d "$out_dir" ] || die "$out_dir: not a directory (mount the SD card's FAT partition first)"
for tool in python3 dtc git make clang ld.lld sha256sum cmp; do
    command -v "$tool" >/dev/null || die "$tool not found"
done

script_dir=$(cd "$(dirname "$0")" && pwd)
fip_py=$script_dir/fip.py
kernel=$build_dir/arch/riscv/rtmux-kernel.bin
initrd=$build_dir/initramfs.cpio
[ -f "$kernel" ] && [ -f "$initrd" ] && [ -f "$build_dir/.config-stamp" ] ||
    die "$kernel, $initrd or $build_dir/.config-stamp missing; run make first"
# Any make rewrites the stamp when the config changes, make defconfig included.
[ "$kernel" -nt "$build_dir/.config-stamp" ] && [ "$initrd" -nt "$build_dir/.config-stamp" ] ||
    die "$build_dir is older than its config; run make"
for opt in THEAD_MAE USR_IN_INITRAMFS; do
    tr ' ' '\n' <"$build_dir/.config-stamp" | grep -qx "CONFIG_$opt=y" ||
        die "$build_dir was built with CONFIG_$opt off; run DEFCONFIG=configs/milkv-duo.config make defconfig && make"
done
load_pa=$(tr ' ' '\n' <"$build_dir/.config-stamp" | sed -n 's/^CONFIG_KERNEL_LOAD_PA=//p')
[ -n "$load_pa" ] && [ $((load_pa)) -eq $((KERNEL_ADDR)) ] ||
    die "$build_dir was built with CONFIG_KERNEL_LOAD_PA=${load_pa:-unset}; booti runs the kernel at $KERNEL_ADDR"
initrd_size=$(wc -c < "$initrd")
[ "$initrd_size" -le "$INITRD_MAX" ] ||
    die "$initrd is $initrd_size bytes, more than the $INITRD_MAX that fit below 0x8a000000"

work=$build_dir/milkv-duo
mkdir -p "$work"
work=$(cd "$work" && pwd)

# 1. The vendor OpenSBI embeds the board DTB; reuse it for upstream OpenSBI.
#    Upstream drivers bind to the first matching compatible, so put the T-Head
#    strings first: the SG2002 PMU quirk on the root node, a CLINT without
#    64-bit MMIO, and a PLIC that delegates access to S-mode. The original
#    strings stay behind them for RTMux and the vendor U-Boot.
python3 "$fip_py" parse "$vendor_fip" --extract "$work/vendor" >/dev/null ||
    die "$vendor_fip: checksum mismatch"
python3 - "$work/vendor/opensbi.bin" "$work/vendor.dtb" <<'EOF'
import struct, sys
b = open(sys.argv[1], 'rb').read()
i = b.find(bytes.fromhex('d00dfeed'))
if i < 0:
    sys.exit('no DTB embedded in the vendor OpenSBI')
open(sys.argv[2], 'wb').write(b[i:i + struct.unpack('>I', b[i + 4:i + 8])[0]])
EOF
dtc -q -I dtb -O dts "$work/vendor.dtb" -o "$work/vendor.dts"
sed -e 's/^\tcompatible = "cvitek,cv181x";/\tcompatible = "sophgo,sg2002", "cvitek,cv181x";/' \
    -e 's/^\t\t\tcompatible = "riscv,clint0";/\t\t\tcompatible = "thead,c900-clint", "riscv,clint0";/' \
    -e 's/^\t\t\tcompatible = "riscv,plic0";/\t\t\tcompatible = "thead,c900-plic", "riscv,plic0";/' \
    "$work/vendor.dts" > "$work/opensbi.dts"
for s in '"sophgo,sg2002", "cvitek,cv181x"' '"thead,c900-clint", "riscv,clint0"' \
    '"thead,c900-plic", "riscv,plic0"'; do
    grep -q "$s" "$work/opensbi.dts" || die "vendor DTB layout changed: $s not applied"
done
dtc -q -I dts -O dtb "$work/opensbi.dts" -o "$work/opensbi.dtb"

# 2. Upstream OpenSBI for SBI v2.0 DBCN (the vendor build is v0.9). It needs a
#    PIE-capable linker, which the bare-metal GNU toolchain lacks; use LLVM.
if [ ! -d "$work/opensbi" ]; then
    git -c advice.detachedHead=false clone -q --depth 1 -b "$OPENSBI_TAG" "$OPENSBI_URL" "$work/opensbi"
fi
[ "$(git -C "$work/opensbi" describe --tags)" = "$OPENSBI_TAG" ] ||
    die "$work/opensbi is not $OPENSBI_TAG"
make -s -C "$work/opensbi" O="$work/opensbi-build" PLATFORM=generic LLVM=1 \
    FW_FDT_PATH="$work/opensbi.dtb" >/dev/null
fw=$work/opensbi-build/platform/generic/firmware/fw_dynamic.bin

# 3. The vendor U-Boot has no saveenv. Point its default sdboot at uEnv.txt.
sdboot="echo Boot RTMux from uEnv.txt ...;fatload mmc 0 $UENV_ADDR uEnv.txt && env import -t -r $UENV_ADDR \${filesize} && run uenvcmd"
python3 "$fip_py" replace-opensbi "$vendor_fip" "$fw" "$work/fip-opensbi.bin" >/dev/null
python3 "$fip_py" patch-env "$work/fip-opensbi.bin" sdboot "$sdboot" "$work/fip.bin" >/dev/null
python3 "$fip_py" parse "$work/fip.bin" >/dev/null || die "generated fip.bin fails its checksums"

# 4. Copy the kernel and initramfs under names that carry their checksum, then
#    switch to the pair with one rename of uEnv.txt, which names it. fip.bin
#    goes in last: its sdboot reads uEnv.txt. The syncs keep the card from
#    getting a rename before the data it points to.
put() # <file> <name>: copy <file> to <out-dir>/<name> unless it is there
{
    cmp -s "$1" "$out_dir/$2" && return
    cp "$1" "$out_dir/$2.new"
    mv "$out_dir/$2.new" "$out_dir/$2"
}
kname=rtmux-kernel-$(sha256sum "$kernel" | cut -c1-8).bin
iname=initramfs-$(sha256sum "$initrd" | cut -c1-8).cpio
put "$kernel" "$kname"
put "$initrd" "$iname"
cp "$work/fip.bin" "$out_dir/fip.bin.new"
rtmux_args="-Dsbi --limit-ram=160M"
if [ -e "$out_dir/uEnv.txt" ] && [ "$force_uenv" = 0 ]; then
    old=$(sed -n '/^rtmux_args=/{s///p;q;}' "$out_dir/uEnv.txt")
    [ -z "$old" ] || rtmux_args=$old
fi
cat > "$out_dir/uEnv.txt.new" <<EOF
rtmux_args=$rtmux_args
uenvcmd=fatload mmc 0 $KERNEL_ADDR $kname && fatload mmc 0 $INITRD_ADDR $iname && setenv initrd_high 0xffffffffffffffff && setenv bootargs \${rtmux_args} && booti $KERNEL_ADDR $INITRD_ADDR:\${filesize} \${fdtcontroladdr}
EOF
sync
mv "$out_dir/uEnv.txt.new" "$out_dir/uEnv.txt"
sync
mv "$out_dir/fip.bin.new" "$out_dir/fip.bin"
sync
h='[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]'
for f in "$out_dir"/rtmux-kernel-$h.bin "$out_dir"/initramfs-$h.cpio \
    "$out_dir"/rtmux-kernel-$h.bin.new "$out_dir"/initramfs-$h.cpio.new; do
    case ${f##*/} in "$kname" | "$iname") ;; *) rm -f "$f" ;; esac
done
[ ! -e "$out_dir/boot.sd" ] ||
    echo "mksd: note: $out_dir/boot.sd is no longer read and can be removed"
sync

cd "$out_dir"
echo "mksd: rtmux_args=$rtmux_args"
sha256sum fip.bin "$kname" "$iname" uEnv.txt
echo "mksd: $out_dir is ready; U-Boot loads uEnv.txt and boots RTMux on power-up"
