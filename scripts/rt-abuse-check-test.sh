#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# rt-abuse-check-test.sh: scripts/rt-abuse-check.py passes the captured
# tests/rt-abuse/pass.log and fails each mutation below with its own reason:
# events out of order or missing, a fatal or watchdog event, a missed deadline,
# figures outside the budget, load that did not run, counters that moved.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
log="$root/tests/rt-abuse/pass.log"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

# PYTHON is the Makefile's interpreter, python3 when run by hand.
check() { "${PYTHON:-python3}" "$root/scripts/rt-abuse-check.py" "$1"; }

check "$log" >/dev/null || { echo "rt-abuse-check-test: the captured log fails" >&2; exit 1; }

# An audited late wake still has to satisfy every other log contract.
sed -e '/^rt-abuse: policy=/s/ max_ns=[0-9]* / max_ns=30000000 /' \
    -e '/^rt-abuse: policy=/s/ misses=0 / misses=1 /' \
    -e '/^critical-task phase=continuing /s/ max_ns=[0-9]* / max_ns=30000000 /' \
    -e '/^critical-task phase=continuing /s/ misses=0 / misses=1 /' \
    -e 's/^RTMux rt-abuse verdict: PASS/RTMux rt-abuse verdict: FAIL/' \
    "$log" >"$tmp/late.log"
awk '/^RTMux rt-abuse verdict: FAIL/ {print "rt-abuse: deadline-only failure"} {print}' "$tmp/late.log" \
    >"$tmp/late.marked" && mv "$tmp/late.marked" "$tmp/late.log"
"${PYTHON:-python3}" "$root/scripts/rt-abuse-check.py" --deadline-only "$tmp/late.log" >/dev/null
sed '/^rt-abuse load: /s/ idle_hogs=0 / idle_hogs=1 /' "$tmp/late.log" >"$tmp/both.log"
if "${PYTHON:-python3}" "$root/scripts/rt-abuse-check.py" --deadline-only "$tmp/both.log" \
    > /dev/null 2>"$tmp/err" || ! grep -qF "a hog did not run" "$tmp/err"; then
    echo "rt-abuse-check-test: deadline audit hid an independent failure" >&2
    exit 1
fi
sed '/^rt-abuse: deadline-only failure/d' "$tmp/late.log" >"$tmp/nomark.log"
if "${PYTHON:-python3}" "$root/scripts/rt-abuse-check.py" --deadline-only "$tmp/nomark.log" \
    > /dev/null 2>&1; then
    echo "rt-abuse-check-test: deadline audit accepted a log without the guest's marker" >&2
    exit 1
fi

# The checker judges one run, so qemu-regress.sh refuses laps of these modes
# before it boots anything.
for mode in rt-abuse rt-abuse-instr; do
    rc=0
    "$root/scripts/qemu-regress.sh" --mode "$mode" --laps 2 >/dev/null 2>"$tmp/err" || rc=$?
    if [ "$rc" -ne 2 ] || ! grep -qF -- "--laps is not valid with $mode" "$tmp/err"; then
        cat "$tmp/err" >&2
        echo "rt-abuse-check-test: qemu-regress.sh --mode $mode --laps 2 was not refused" >&2
        exit 1
    fi
done

# expect_fail NAME REASON: the mutated $tmp/m.log must fail, saying REASON.
expect_fail() {
    if check "$tmp/m.log" >/dev/null 2>"$tmp/err"; then
        echo "rt-abuse-check-test: $1 passed" >&2
        exit 1
    fi
    grep -qF -- "$2" "$tmp/err" || {
        cat "$tmp/err" >&2
        echo "rt-abuse-check-test: $1 failed without '$2'" >&2
        exit 1
    }
    echo "rt-abuse-check-test: ok   $1 fails"
}

# mutate NAME REASON SED-SCRIPT
mutate() {
    sed "$3" "$log" >"$tmp/m.log"
    expect_fail "$1" "$2"
}

# swap NAME REASON A B: the first lines matching A and B change places.
swap() {
    awk -v a="$3" -v b="$4" '
        { line[NR] = $0 }
        !ia && index($0, a) { ia = NR }
        !ib && index($0, b) { ib = NR }
        END { t = line[ia]; line[ia] = line[ib]; line[ib] = t
              for (i = 1; i <= NR; i++) print line[i] }' "$log" >"$tmp/m.log"
    expect_fail "$1" "$2"
}

# drop_first NAME REASON A: the first line matching A goes (awk, since a
# first-match sed address is a GNU extension).
drop_first() {
    awk -v a="$3" '!done && index($0, a) { done = 1; next } { print }' \
        "$log" >"$tmp/m.log"
    expect_fail "$1" "$2"
}

swap "restart before the fault" "event 3 (fault)" "action=reaped" "action=restarted"
swap "continuing before the restart" "event 6 (recovery applied)" \
    "action=restarted" "critical-task phase=continuing"
swap "kernel alive before continuing" "event 7 (scheduler continuing)" \
    "critical-task phase=continuing" "kernel-alive "
drop_first "no capability denial" "7 story events, want 8" "cause=withheld-ipc-cap"
mutate "a second restart" "9 story events, want 8" \
    '/action=restarted/p'
mutate "the old connection still worked" "event 4 (stale connection fails closed)" \
    's/cause=stale-connection action=return-EBADF/cause=stale-connection action=return-EOK/'
mutate "a FATAL line" "FATAL at line" \
    '$a\
[2] FATAL: mark_running process=NULL cpu=1 tid=2 state=1 new=0 type=0'
mutate "a hart watchdog report" "hartwatch at line" \
    '$a\
[0] hartwatch: hart 2 silent 3000 ms t=1 pid=1 tid=1'
mutate "a missed deadline" "1 deadlines missed" \
    '/^rt-abuse: policy=/s/ misses=0 / misses=1 /'
mutate "the guest's own budget" "the guest's budget" \
    '/^rt-abuse: policy=/s/ budget_ns=[0-9]* / budget_ns=999999999999 /'
mutate "a worst case over the budget" "over the" \
    '/^rt-abuse: policy=/s/ max_ns=[0-9]* / max_ns=999999999999 /'
mutate "a negative worst case" "are not ordered" \
    '/^rt-abuse: policy=/s/ max_ns=[0-9]* / max_ns=-5 /'
mutate "a p99 above the worst case" "are not ordered" \
    '/^rt-abuse: policy=/s/ p99_ns=[0-9]* / p99_ns=19999999 /'
mutate "load read after the last period" "the fill did not both run" \
    '/^rt-abuse phases: /s/ snap_to=[0-9]* / snap_to=10000 /'
mutate "no period in the fault window" "no period fell inside" \
    '/^rt-abuse: policy=/s/ window_periods=[0-9]* / window_periods=0 /'
mutate "a hog that never ran" "a hog did not run" \
    '/^rt-abuse load: /s/ idle_hogs=0 / idle_hogs=1 /'
mutate "a crash child with the wrong status" "not reaped with its signal" \
    '/^rt-abuse load: /s/ crash_wrong=0 / crash_wrong=1 /'
mutate "a crash child in no outcome" "do not account for" \
    '/^rt-abuse load: /s/ crash_children=[0-9]* / crash_children=999 /'
mutate "a negative crash outcome" "do not account for" \
    '/^rt-abuse load: /s/ crash_excused=0 / crash_excused=-1 /'
mutate "a fill that was never refused" "did not reach refusal" \
    '/^rt-abuse load: /s/ fill_errno=[A-Z]* / fill_errno=none /'
mutate "a fill whose memory did not come back" "was not free again" \
    '/^rt-abuse load: /s/ fill_recovered=1 / fill_recovered=0 /'
mutate "a fill whose memory came back late" "to come back, not 0 to 1000 ms" \
    '/^rt-abuse load: /s/ fill_recover_ms=[0-9]*/ fill_recover_ms=5000/'
mutate "a negative fill recovery time" "to come back, not 0 to 1000 ms" \
    '/^rt-abuse load: /s/ fill_recover_ms=[0-9]*/ fill_recover_ms=-1/'
mutate "no fill recovery time" "no integer fill_recover_ms" \
    '/^rt-abuse load: /s/ fill_recover_ms=[0-9]*//'
mutate "a fill past the last period" "the fill did not both run" \
    '/^rt-abuse phases: /s/ fill_to=[0-9]* / fill_to=10000 /'
mutate "a realtime-path heap allocation" "kernel heap allocation" \
    '/^RTMux rt-abuse: kheap.rt_allocs /s/after=[0-9]*/after=99/'
mutate "a logger that was restarted" "the logger did not record" \
    '/^rt-abuse scenario: /s/ logger_after=[0-9]* / logger_after=999 /'
mutate "no guest verdict" "no guest PASS verdict" \
    '/^RTMux rt-abuse verdict: PASS/d'

echo "rt-abuse-check-test: ok"
