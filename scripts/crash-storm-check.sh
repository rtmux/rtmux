#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# crash-storm-check.sh LOG ITERATIONS: the verdict on a crash-storm run's console
# log, shared by scripts/qemu-regress.sh (mode crash-storm) and the board script
# scripts/fu740-crash-storm.sh, and tested by scripts/fu740-smoke-test.sh.
#
# The guest (tests/userland/crash-storm.c) reports what it can see: every child
# reaped with its kind's signal, the kernel object gauges back at their values
# from before the storm, and the heartbeat's longest gap within its bound. This
# adds what only the log shows: the kernel's "user fault:" reports stay within
# the per-call-site rate limit (kernel/include/log.h) and one of them carries the
# suppressed count, and nothing printed a crash signature (a kernel crash dump,
# roottask's RT:CRASH, a FATAL line) or a fatal setup error.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
. "$root/scripts/crash-signatures.sh"

if [ "$#" -ne 2 ]; then
    echo "usage: scripts/crash-storm-check.sh LOG ITERATIONS" >&2
    exit 2
fi
log=$1
iterations=$2
case "$iterations" in ''|*[!0-9]*|0) echo "crash-storm-check: bad ITERATIONS" >&2; exit 2 ;; esac

# The heartbeat contract (a 10 ms SCHED_FIFO 50 heartbeat never kept off the CPU
# for more than 100 ms): held here, not taken from the guest, so a guest that
# relaxed its own bound still fails.
GAP_BOUND_US=100000
HEARTBEAT_PRIORITY=50

fail()
{
    echo "crash-storm-check: $*" >&2
    exit 1
}

# The serial console ends lines with CR LF.
text=$(tr -d '\r' <"$log")

# One summary per storm (several under qemu-regress.sh --laps); every one must
# hold, and each must be followed by the guest's PASS verdict.
storms=$(printf '%s\n' "$text" | grep -c '^crash-storm: iterations=' || true)
[ "$storms" -gt 0 ] || fail "no crash-storm summary line"
passes=$(printf '%s\n' "$text" | grep -cx 'RTMux crash-storm verdict: PASS' || true)
[ "$passes" -eq "$storms" ] || fail "$passes guest PASS verdicts for $storms storms"
if printf '%s\n' "$text" | grep -qE '^RTMux crash-storm( verdict)?: FAIL'; then
    fail "a crash-storm FAIL marker"
fi
# Each summary is followed at once by its own verdict.
printf '%s\n' "$text" | awk '
    pending && $0 != "RTMux crash-storm verdict: PASS" { bad = 1 }
    { pending = 0 }
    /^crash-storm: iterations=/ { pending = 1 }
    END { exit bad || pending }' || fail "a summary not followed by its PASS verdict"

field()
{
    printf '%s\n' "$summary" | sed -nE "s/.* $1=([^ ]+).*/\\1/p"
}
gap_max=0
for summary in $(printf '%s\n' "$text" | grep '^crash-storm: iterations=' | tr ' ' '|'); do
    summary=$(printf '%s' "$summary" | tr '|' ' ')
    [ "$(field iterations)" = "$iterations" ] ||
        fail "ran $(field iterations) iterations, expected $iterations"
    [ "$(field reaped)" = "$iterations" ] ||
        fail "$(field reaped) of $iterations children reaped with their signal"
    [ "$(field gauges)" = settled ] || fail "kernel object gauges did not settle"
    gap=$(field max_gap_us)
    bound=$(field gap_bound_us)
    beats=$(field beats)
    for v in "$gap" "$bound" "$beats"; do
        case "$v" in ''|*[!0-9]*) fail "missing heartbeat figures: $summary" ;; esac
    done
    [ "$bound" -eq "$GAP_BOUND_US" ] || fail "the guest's gap bound is $bound us, not $GAP_BOUND_US"
    [ "$beats" -gt 0 ] || fail "the heartbeat never woke during the storm"
    [ "$(field heartbeat_policy)" = fifo ] &&
        [ "$(field heartbeat_priority)" = "$HEARTBEAT_PRIORITY" ] ||
        fail "the heartbeat did not run SCHED_FIFO at $HEARTBEAT_PRIORITY"
    [ "$gap" -le "$GAP_BOUND_US" ] || fail "heartbeat gap ${gap} us above ${GAP_BOUND_US} us"
    [ "$gap" -le "$gap_max" ] || gap_max=$gap
done

# Four of the five kinds are memory or instruction faults the kernel reports;
# abort() is a signal the child raises, which it does not.
faults=$(( (iterations / 5 * 4 + iterations % 5 - (iterations % 5 > 3 ? 1 : 0)) * storms ))
burst=$(sed -nE 's/^#define[[:space:]]+KPRINTF_RL_BURST[[:space:]]+([0-9]+).*/\1/p' \
    "$root/kernel/include/log.h")
interval=$(sed -nE 's/^#define[[:space:]]+KPRINTF_RL_INTERVAL[[:space:]]+([0-9]+).*/\1/p' \
    "$root/kernel/include/log.h")
[ -n "$burst" ] && [ -n "$interval" ] || fail "cannot read the rate limit from kernel/include/log.h"
limit=$((burst + (faults + interval - 1) / interval + 1))
lines=$(printf '%s\n' "$text" | grep -c 'user fault: ' || true)
[ "$lines" -le "$limit" ] || fail "$lines 'user fault:' lines for $faults faults, limit $limit"
# The burst prints whatever else is suppressed: fewer lines means the faults
# were not reported (or not taken).
need=$((faults < burst ? faults : burst))
[ "$lines" -ge "$need" ] || fail "$lines 'user fault:' lines for $faults faults, at least $need"
if [ "$faults" -gt $((burst + interval - 1)) ]; then
    printf '%s\n' "$text" | grep 'user fault: ' | grep -Eq 'suppressed, [0-9]+ total\)' ||
        fail "no 'user fault:' report carries a suppressed count"
fi

# The children fault in user mode, which the kernel reports in one line, so any
# crash signature is the kernel or roottask failing.
if signature=$(crash_signature_report "$log" "$RTMUX_BAD_RE"); then
    fail "a crash signature
$signature"
fi

echo "crash-storm-check: ok ($storms x $iterations iterations, $lines 'user fault:' lines for" \
    "$faults faults (limit $limit), heartbeat gap $gap_max us (bound $GAP_BOUND_US us))"
