#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# A mode with a min-cpus floor refuses a CPUS below it, and a CPUS that is no
# number, before it builds or boots anything.
set -eu
. "$(dirname "$0")/fixture.sh"
# No guest may start: the refusal comes first.
fixture_guest <<'GUEST'
#!/bin/sh
echo 'emu.sh started' >&2
exit 1
GUEST
floor=$(sed -n 's/^pte-partial .*min-cpus=\([0-9][0-9]*\).*/\1/p' scripts/qemu-modes.txt)
test -n "$floor"
for cpus in four 2x "$((floor - 1))"; do
    case "$cpus" in
        *[!0-9]*) want="CPUS must be a number of harts, got CPUS='$cpus'" ;;
        *) want="pte-partial needs CPUS >= $floor" ;;
    esac
    rc=0
    CPUS="$cpus" scripts/qemu-regress.sh --mode pte-partial --timeout 5 >out.log 2>&1 || rc=$?
    if [ "$rc" -ne 2 ] || ! grep -Fq "$want" out.log ||
       grep -Fq 'emu.sh started' out.log; then
        echo "qemu-regress accepted CPUS='$cpus' for pte-partial (rc $rc):" >&2
        cat out.log >&2
        exit 1
    fi
done
echo 'PASS: a CPUS that is no number or under min-cpus is refused'
