#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# vcpu-steal-window-test.sh: `vcpu-steal.py window` calls a run whose lateness
# the QEMU threads' run-queue wait explains invalid (exit 3), and one whose
# threads barely waited a failure (exit 1), as an in-guest hog leaves it.
# `vcpu-steal.py audit` does the same for one late wake of rt-abuse's critical
# task, placed on the host clock by its beacons, from the wait inside its own
# window: a thread that waited then makes the run invalid, a host that did not
# wait leaves a failure, and wait far from the wake does not excuse it. Waits
# shorter than the poll period count by their sum, less what may be older than
# the window.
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

# One wake 30 ms late (bound 20 ms), measured at guest time 0.3 s, with beacons
# every 8 ms from time 0 at a 10 MHz counter. QEMU's threads are polled every
# 10 ms; the thread's counter grows by 31 ms between the polls at 0.29 s and
# 0.30 s ("near"), or between those at 0.39 s and 0.40 s ("far"), or by 31 ms
# just as the window opens at 0.27 s ("before"). "turns" and "slivers" are
# polled every 5 ms, and the counter grows at every poll, as that of a thread
# that shares its CPU does: by 3 ms, which adds up to more than the 10 ms to be
# explained, and by 1 ms, which does not. In "twins" two threads of one name grow
# by 1.5 ms each: neither explains the wake, and their waits may be the same time.
"$py" - "$tmp" <<'EOT'
import calendar, sys
tmp = sys.argv[1]
base = calendar.timegm((2026, 12, 14, 10, 0, 0))
def stamp(ns):
    import time
    s, f = divmod(ns, 10**9)
    g = time.gmtime(base + s)
    return "%04d-%02d-%02dT%02d:%02d:%02d.%06dZ" % (g[0], g[1], g[2], g[3], g[4], g[5], f // 1000)
with open(tmp + "/trace", "w") as f:
    for v in (0x52544D58, 0x42434E53):
        f.write(f"{stamp(0)} goldfish_rtc_write addr 0x14 value 0x{v:x}\n")
    for k in range(0, 80):
        t = k * 8_000_000
        f.write(f"{stamp(t)} goldfish_rtc_write addr 0x14 value 0x{t // 100:x}\n")
        f.write(f"{stamp(t + 1000)} goldfish_rtc_write addr 0x14 value 0x{(t + 1000) // 100:x}\n")
for name, at, step in (("near", 300_000_000, 0), ("far", 400_000_000, 0),
                       ("before", 280_000_000, 0), ("none", None, 0),
                       ("turns", None, 3_000_000), ("slivers", None, 1_000_000),
                       ("twins", None, 1_500_000)):
    with open(tmp + "/sched-" + name, "w") as f:
        twins = name == "twins"
        names = ("worker", "worker") if twins else ("CPU0/TCG", "main")
        f.write("# pid 1\n# thread 11 %s\n# thread 12 %s\n" % names)
        wait = 0
        poll = 5_000_000 if step else 10_000_000
        for t in range(0, 550_000_000, poll):
            if at is not None and t >= at:
                wait = 31_000_000
            wait += step
            other = wait if twins else 0
            f.write(f"{base * 10**9 + t} {base * 10**9 + t + 1000} "
                    f"1:0 11:{wait} 12:{other}\n")
with open(tmp + "/log", "w") as f:
    f.write("init_qtime: cycles_per_sec=10000000 timer_rate=100 intr=5\n")
    f.write("rt-abuse-wake: critical over-bound i=299 late_ns=30000000 "
            "wake_ticks=3000000-3000010 fire_cpu=-1 target_cpu=-1 main_loop=1\n")
    f.write("rt-abuse-wake: critical UNAUDITED 1 of 10000 wakes over the 20000000 ns bound left\n")
    f.write("rt-abuse-wake: AUDIT-REQUIRED 1 wakes left to the host audit\n")
EOT

audit_expect() {
    want=$1 name=$2 sched=$3
    rc=0
    "$py" "$root/scripts/vcpu-steal.py" audit --expect-samples --trace "$tmp/trace" \
        --sched "$tmp/$sched" <"$tmp/log" >"$tmp/audit.out" || rc=$?
    if [ "$rc" -ne "$want" ]; then
        cat "$tmp/audit.out" >&2
        echo "vcpu-steal-window-test: $name: exit $rc, want $want" >&2
        exit 1
    fi
    echo "vcpu-steal-window-test: ok   $name"
}
audit_expect 3 "audit: a thread's wait inside the wake's window excuses it" sched-near
audit_expect 1 "audit: wait a tenth of a second away does not" sched-far
audit_expect 1 "audit: a wait that may have ended as the window opened does not" sched-before
audit_expect 3 "audit: many waits shorter than a poll excuse it by their sum" sched-turns
audit_expect 1 "audit: short waits that add up to less than the excess do not" sched-slivers
audit_expect 1 "audit: short waits of two threads of one name are not one sum" sched-twins
audit_expect 1 "audit: an idle host does not" sched-none
echo "vcpu-steal-window-test: ok"
