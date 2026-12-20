# SPDX-License-Identifier: Apache-2.0
# Sourced by the tests here: run scripts/qemu-regress.sh from a scratch copy of
# the scripts it needs, in a work directory removed on exit, with the caller's
# environment kept out of it. The caller stands in for the guest by writing
# scripts/emu.sh with fixture_guest.
root=$(CDPATH='' cd -- "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
work=$(CDPATH='' cd -- "$work" && pwd)
trap 'rm -rf "$work"' EXIT
mkdir "$work/scripts"
for script in qemu-regress.sh qemu-modes.txt qemu-headless.sh crash-signatures.sh; do
    cp "$root/scripts/$script" "$work/scripts/"
done
cd "$work"
export TMPDIR="$work"
unset QEMU_REGRESS_LOG_DIR EMU_QEMU_OPTS TEST_DUMPS RTMUX_TIMEOUT_SCALE

# fixture_guest: make standard input the guest, scripts/emu.sh.
fixture_guest()
{
    cat > scripts/emu.sh
    chmod +x scripts/emu.sh
}
