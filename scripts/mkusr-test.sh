#!/usr/bin/env bash
# Bad arguments to mkusr.sh, and a failed /usr build under emu.sh, must stop
# before mkromfs writes an image.
set -eu

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

fail()
{
    echo "mkusr-test: FAIL: $*" >&2
    exit 1
}

# Stand-in mkromfs, called as: mkromfs -s <MiB> [-o <spec>]... <out> <dir>.
cat >"$tmp/mkromfs" <<'EOF'
#!/bin/sh
echo "$2" >"${0%/*}/mkromfs.log"
shift 2
while [ "$1" = -o ]; do
    echo "$2" >>"${0%/*}/owners.log"
    shift 2
done
cp -pR "$2" "${0%/*}/tree"
: >"$1"
EOF
# Stand-in zic, called as: zic -d <dir> <input>.
cat >"$tmp/zic" <<'EOF'
#!/bin/sh
: >"$2/UTC"
EOF
chmod +x "$tmp/mkromfs" "$tmp/zic"
echo extra >"$tmp/extra"
mkdir "$tmp/a:b"
echo colon >"$tmp/a:b/extra"

# expect_reject <status> <what> <mkusr.sh args before mkromfs and out>...
expect_reject()
{
    local want=$1 what=$2 status=0
    shift 2
    "$root/scripts/mkusr.sh" "$@" "$tmp/mkromfs" "$tmp/out.romfs" \
        >"$tmp/log" 2>&1 || status=$?
    [ "$status" -eq "$want" ] || fail "$what: status $status, want $want"
    [ ! -e "$tmp/mkromfs.log" ] || fail "$what reached mkromfs"
    [ ! -e "$tmp/out.romfs" ] || fail "$what left an image"
}

# With no zic, status 2 also proves that the options are checked first.
export ZIC="$tmp/no-zic"
for s in 0 -1 00 abc 1x '' 4294967297; do
    expect_reject 2 "-s '$s'" -s "$s"
done
for dst in '' /etc/x .. ../x a/../../x a/.. . ./x a/./x share/ share//x; do
    expect_reject 2 "-a dst '$dst'" -a "$tmp/extra:$dst"
done
expect_reject 2 "-a without ':'" -a "$tmp/extra"
expect_reject 2 "-a without src" -a ":share/extra"
expect_reject 2 "extra operand" "$tmp/extra"
expect_reject 1 "missing zic"
grep -q '^gen-zoneinfo: no ' "$tmp/log" || fail "missing zic not reported"

export ZIC="$tmp/zic"
expect_reject 1 "-a onto a directory" -a "$tmp/extra:share"
expect_reject 1 "-a with a missing src" -a "$tmp/missing:share/extra"

# A restrictive umask and -a source must not reach the image's modes.
chmod 600 "$tmp/extra"
(umask 077 && "$root/scripts/mkusr.sh" -s 2 -a "$tmp/extra:conf/passwd" \
    -a "$tmp/extra:conf/shadow" \
    -a "$tmp/a:b/extra:share/new/colon" "$tmp/mkromfs" "$tmp/out.romfs") ||
    fail "valid arguments rejected"
[ "$(cat "$tmp/mkromfs.log")" = 2 ] || fail "mkromfs not run with -s 2"
cmp "$tmp/extra" "$tmp/tree/conf/passwd" || fail "-a lost to a built-in file"
cmp "$tmp/a:b/extra" "$tmp/tree/share/new/colon" || fail "src with ':' lost"
[ -e "$tmp/tree/share/zoneinfo/UTC" ] || fail "no zone files"

# expect_mode <octal> <path in the image>
expect_mode()
{
    [ -n "$(find "$tmp/tree/$2" -prune -perm "$1")" ] ||
        fail "$2 does not have mode $1"
}
expect_mode 755 .
expect_mode 644 conf/passwd
expect_mode 600 conf/shadow
expect_mode 755 conf
expect_mode 755 sbin/sysinit/level1.sh
expect_mode 644 share/new/colon
expect_mode 640 share/perm/group-file
expect_mode 710 share/perm/group-dir
expect_mode 700 share/perm/private-dir
grep -qx 'share/perm/group-file:0:4242' "$tmp/owners.log" ||
    fail "no owner for the group-only file"

# An initramfs must not carry the /usr image, password hashes and all, where
# others than root may read it.
mkdir "$tmp/initramfs"
: >"$tmp/initramfs/usr.romfs"
for mode in 600 644 640; do
    chmod "$mode" "$tmp/initramfs/usr.romfs"
    (cd "$tmp/initramfs" && find . | cpio -H newc -o) >"$tmp/cpio" 2>/dev/null
    status=0
    "${PYTHON:-python3}" "$root/scripts/cpio-set-owner.py" "$tmp/cpio" \
        >"$tmp/log" 2>&1 || status=$?
    [ "$((status != 0))" -eq "$((mode != 600))" ] ||
        fail "usr.romfs of mode $mode: cpio-set-owner status $status"
done

# Kconfig refuses a size outside its range, and only that.
set_size()
{
    (cd "$root" && KCONFIG_CONFIG="$tmp/kconfig" "${PYTHON:-python3}" \
        tools/kconfig/setconfig.py --kconfig Kconfig \
        USR_IN_INITRAMFS=y "USR_ROMFS_SIZE=$1") >"$tmp/log" 2>&1
}
for s in 1 16; do
    set_size "$s" || fail "Kconfig refused USR_ROMFS_SIZE=$s"
done
for s in 0 -1 17; do
    ! set_size "$s" || fail "Kconfig accepted USR_ROMFS_SIZE=$s"
done

# emu.sh stops when mkusr.sh fails: no nvme.img, no QEMU.
cat >"$tmp/fake-qemu" <<EOF
#!/bin/sh
: >"$tmp/qemu-ran"
EOF
chmod +x "$tmp/fake-qemu"
mkdir -p "$tmp/build/arch/riscv" "$tmp/build/tools/host"
: >"$tmp/build/arch/riscv/rtmux-kernel"
# Newer than its source, so emu.sh's make leaves it alone.
cp "$tmp/mkromfs" "$tmp/build/tools/host/mkromfs"
if ZIC="$tmp/no-zic" QEMU="$tmp/fake-qemu" BUILD_DIR="$tmp/build" \
        "$root/scripts/emu.sh" >"$tmp/log" 2>&1; then
    fail "emu.sh succeeded with mkusr.sh failing"
fi
grep -q '^gen-zoneinfo: no ' "$tmp/log" || fail "emu.sh failed elsewhere"
[ ! -e "$tmp/build/images/nvme.img" ] || fail "emu.sh left nvme.img"
[ ! -e "$tmp/qemu-ran" ] || fail "emu.sh started QEMU"
[ ! -e "$tmp/build/tools/host/mkromfs.log" ] || fail "emu.sh reached mkromfs"

echo "mkusr-test: PASS"
