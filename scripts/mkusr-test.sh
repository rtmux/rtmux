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

# Stand-in mkromfs, called as: mkromfs -s <MiB> <out> <dir>.
cat >"$tmp/mkromfs" <<'EOF'
#!/bin/sh
echo "$2" >"${0%/*}/mkromfs.log"
cp -R "$4" "${0%/*}/tree"
: >"$3"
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

"$root/scripts/mkusr.sh" -s 2 -a "$tmp/extra:conf/passwd" \
    -a "$tmp/a:b/extra:share/new/colon" "$tmp/mkromfs" "$tmp/out.romfs" ||
    fail "valid arguments rejected"
[ "$(cat "$tmp/mkromfs.log")" = 2 ] || fail "mkromfs not run with -s 2"
cmp "$tmp/extra" "$tmp/tree/conf/passwd" || fail "-a lost to a built-in file"
cmp "$tmp/a:b/extra" "$tmp/tree/share/new/colon" || fail "src with ':' lost"
[ -e "$tmp/tree/share/zoneinfo/UTC" ] || fail "no zone files"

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
