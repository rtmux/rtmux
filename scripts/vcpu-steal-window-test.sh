#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# vcpu-steal-window-test.sh: `vcpu-steal.py window` calls a run whose lateness
# the QEMU threads' run-queue wait explains invalid (exit 3), and one whose
# threads barely waited a failure (exit 1), as an in-guest hog leaves it.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
py="${PYTHON:-python3}"

# Two threads; their cumulative wait (ns) at the start and the end of the run.
cat >"$tmp/starved" <<'EOT'
# pid 1
# thread 11 CPU0/TCG
1 2 11:1000 12:2000
3 4 11:900001000 12:700002000
EOT
cat >"$tmp/idle" <<'EOT'
# pid 1
# thread 11 CPU0/TCG
1 2 11:1000 12:2000
3 4 11:51000 12:52000
EOT

expect() {
    want=$1 name=$2
    shift 2
    rc=0
    "$py" "$root/scripts/vcpu-steal.py" window "$@" >/dev/null || rc=$?
    if [ "$rc" -ne "$want" ]; then
        echo "vcpu-steal-window-test: $name: exit $rc, want $want" >&2
        exit 1
    fi
    echo "vcpu-steal-window-test: ok   $name"
}

expect 3 "starved host explains 118 ms of lateness" --sched "$tmp/starved" --late-ns 118000000 --budget-ns 20000000
expect 1 "an idle host does not explain it" --sched "$tmp/idle" --late-ns 118000000 --budget-ns 20000000
expect 1 "a hog (FIFO 70, 30 ms late) is no host effect" --sched "$tmp/idle" --late-ns 30000000 --budget-ns 20000000
expect 0 "nothing over the budget" --sched "$tmp/idle" --late-ns 15000000 --budget-ns 20000000
expect 1 "no sample file" --sched "$tmp/none" --late-ns 30000000 --budget-ns 20000000
echo "vcpu-steal-window-test: ok"
