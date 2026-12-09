#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=${TMPDIR:-/tmp}/rtmux-trace-budget-test.$$
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

mkdir -p "$tmp"
cat >"$tmp/sched.csv" <<'CSV'
event,count
state_running,1

measure_summary,mode,count,min_ns,p50_ns,p99_ns,max_ns
measure_summary,net,3,100,200,300,400
measure_summary,net-rt,5,10,20,30,40
measure_summary,kcall_msg_replyv,7,1000,1100,1200,1300
CSV
cat >"$tmp/guest.log" <<'LOG'
lkl-measure: mode=net samples=2 max_ns=500 p99_ns=450 p50_ns=200 min_ns=100
LOG

COMMON="--command c --config-hash sha256:abc --target t --opensbi o --kernel-git-sha s --date 2026-07-07"
FS="qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT"
NET="qemu-only PB-TIMER-RDTIME, PB-DMA-COHERENT, PB-IOMMU-UNDESCRIBED"

# Mixed run: LKL fs/net base rows plus a kcall row, a pi_boost row and the
# remaining known LKL modes in one CSV.  Each row cites by its own class, never by the run's mode.
cat >"$tmp/mixed.csv" <<'CSV'
measure_summary,mode,count,min_ns,p50_ns,p99_ns,max_ns
measure_summary,fs,4,1,2,3,4
measure_summary,net,3,100,200,300,400
measure_summary,net-rt,5,10,20,30,40
measure_summary,kcall_msg_replyv,7,1000,1100,1200,1300
measure_summary,pi_boost,2,5,6,7,8
measure_summary,fs-rt,6,9,10,11,12
measure_summary,net-blocked,8,1,2,3,4
measure_summary,net-revoke,9,5,6,7,8
CSV
cat >"$tmp/guest.log" <<'LOG'
lkl-measure: mode=net samples=2 max_ns=500 p99_ns=450 p50_ns=200 min_ns=100
LOG
# shellcheck disable=SC2086
"${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" "$tmp/mixed.csv" $COMMON \
    --platform-fs "$FS" --platform-net "$NET" \
    --platform-host "qemu-only PB-TIMER-RDTIME" \
    --guest-log "$tmp/guest.log" >"$tmp/budget.md"
"${PYTHON:-python3}" "$root/scripts/rt-budgets-check.py" "$tmp/budget.md"
# block_platform CLASS: the platform line of the block whose class is CLASS
block_platform()
{
    awk -v c="class: $1" '$0 == c { f = 1 } f && /^platform: / { print; exit }' "$tmp/budget.md"
}
test "$(block_platform 'LKL ext4 traced request round trip')" = "platform: $FS"
test "$(block_platform 'LKL network traced request round trip')" = "platform: $NET"
test "$(block_platform 'LKL network traced under-load native wake')" = "platform: $NET"
test "$(block_platform 'kcall-msg_replyv')" = "platform: qemu-only PB-TIMER-RDTIME"
test "$(block_platform 'priority-inheritance boost span')" = "platform: qemu-only PB-TIMER-RDTIME"
test "$(block_platform 'LKL ext4 traced under-load native wake')" = "platform: $FS"
test "$(block_platform 'LKL network traced blocked-poll timeout')" = "platform: $NET"
test "$(block_platform 'LKL network traced revoke')" = "platform: $NET"
# the kcall and pi rows must not pick up the LKL base (DMA) citation: the
# fs, fs-rt, net, net-rt, net-blocked and net-revoke blocks cite it, no more
test "$(grep -c 'PB-DMA-COHERENT' "$tmp/budget.md")" = 6
grep -q '^samples: 2$' "$tmp/budget.md"
grep -q '^max-ns: 500$' "$tmp/budget.md"
grep -q '^budget-ns: 2000000$' "$tmp/budget.md"
grep -Fq "histogram-artifact: $(cd "$tmp" && pwd)/mixed.csv" "$tmp/budget.md"

# A kcall-only run needs no per-class option at all.
printf 'measure_summary,mode,count,min_ns,p50_ns,p99_ns,max_ns\nmeasure_summary,kcall_x,1,1,1,1,1\n' \
    >"$tmp/kcall.csv"
# shellcheck disable=SC2086
"${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" "$tmp/kcall.csv" $COMMON >"$tmp/kcall.md"
grep -q '^platform: qemu-only PB-TIMER-RDTIME$' "$tmp/kcall.md"

# teardown-span rounds: one block per process count of the gated-channel revoke
# and per attachment count of the interrupt release, from the round with the
# lowest median (the one the probe gates on), timer-only like the kcall rows.
cat >"$tmp/teardown.log" <<'LOG'
teardown-span: procs=8 round=0 samples=31 min_ns=2200 p50_ns=2400 p99_ns=2600 max_ns=4100
teardown-span: procs=8 round=1 samples=31 min_ns=2200 p50_ns=2300 p99_ns=2500 max_ns=3900
teardown-span: procs=512 round=0 samples=31 min_ns=2500 p50_ns=2500 p99_ns=2900 max_ns=4700
teardown-span: procs=512 round=1 samples=31 min_ns=2500 p50_ns=2600 p99_ns=2700 max_ns=5700
teardown-span: base_procs=8 base_p50_ns=2300 full_procs=512 full_p50_ns=2500 ratio_x1000=1086 limit_x1000=1200
teardown-span: PASS
teardown-span: interrupt_release attached=0 round=0 samples=31 min_ns=3100 p50_ns=3400 p99_ns=3900 max_ns=6100
teardown-span: interrupt_release attached=0 round=1 samples=31 min_ns=3100 p50_ns=3300 p99_ns=3800 max_ns=5200
teardown-span: interrupt_release attached=256 round=0 samples=31 min_ns=3200 p50_ns=3500 p99_ns=4100 max_ns=6900
teardown-span: interrupt_release attached=256 round=1 samples=31 min_ns=3200 p50_ns=3600 p99_ns=4000 max_ns=7400
teardown-span: interrupt_release_scale base_attached=0 base_p50_ns=3300 full_attached=256 full_p50_ns=3500 sources=8 per_source=32 ratio_x1000=1060 limit_x1000=2000
teardown-span: interrupt_release_scale PASS
LOG
# shellcheck disable=SC2086
"${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" --teardown-log "$tmp/teardown.log" $COMMON \
    >"$tmp/teardown.md"
"${PYTHON:-python3}" "$root/scripts/rt-budgets-check.py" "$tmp/teardown.md"
test "$(grep -c '^```rt-budget$' "$tmp/teardown.md")" = 4
test "$(grep -A11 'class: teardown span, gated-channel revoke, 8 processes' "$tmp/teardown.md" |
        grep -E '^(platform|p99-ns|max-ns): ' | tr '\n' ' ')" = \
    "platform: qemu-only PB-TIMER-RDTIME max-ns: 3900 p99-ns: 2500 "
grep -q '^class: teardown span, gated-channel revoke, 512 processes$' "$tmp/teardown.md"
grep -q '^max-ns: 4700$' "$tmp/teardown.md"
test "$(grep -A11 'class: teardown span, interrupt release, 0 system attachments' "$tmp/teardown.md" |
        grep -E '^(platform|p99-ns|max-ns|samples): ' | tr '\n' ' ')" = \
    "platform: qemu-only PB-TIMER-RDTIME samples: 31 max-ns: 5200 p99-ns: 3800 "
grep -q '^class: teardown span, interrupt release, 256 system attachments$' "$tmp/teardown.md"
grep -q '^max-ns: 6900$' "$tmp/teardown.md"
# A log holding an earlier run before the last one: only the last run's rows
# back its verdict and become blocks, so the earlier run's lower median at 8
# processes must not leak into them.
{
    printf '%s\n' \
        "teardown-span: procs=8 round=0 samples=31 min_ns=1000 p50_ns=1100 p99_ns=1200 max_ns=1300" \
        "teardown-span: procs=512 round=0 samples=31 min_ns=1100 p50_ns=1200 p99_ns=1300 max_ns=1400" \
        "teardown-span: base_procs=8 base_p50_ns=1100 full_procs=512 full_p50_ns=1200 ratio_x1000=1090 limit_x1000=1200" \
        "teardown-span: interrupt_release attached=0 round=0 samples=31 min_ns=1000 p50_ns=1100 p99_ns=1200 max_ns=1300" \
        "teardown-span: interrupt_release attached=256 round=0 samples=31 min_ns=1100 p50_ns=1200 p99_ns=1300 max_ns=1400" \
        "teardown-span: interrupt_release_scale base_attached=0 base_p50_ns=1100 full_attached=256 full_p50_ns=1200 sources=8 per_source=32 ratio_x1000=1090 limit_x1000=2000"
    cat "$tmp/teardown.log"
} >"$tmp/teardown-two.log"
# shellcheck disable=SC2086
"${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" --teardown-log "$tmp/teardown-two.log" \
    $COMMON >"$tmp/teardown-two.md"
# the blocks differ only in the log they cite
grep -v '^histogram-artifact: ' "$tmp/teardown.md" >"$tmp/teardown-one.cmp"
grep -v '^histogram-artifact: ' "$tmp/teardown-two.md" >"$tmp/teardown-two.cmp"
cmp -s "$tmp/teardown-one.cmp" "$tmp/teardown-two.cmp" || {
    echo "rt-trace-budget-test: teardown blocks drew on an earlier run's rows" >&2
    exit 1
}

# The verdict line is the host's to judge too, against the rows it rests on: a
# missing verdict, a limit the probe loosened, a ratio the medians do not give,
# one over the limit, a verdict whose counts or medians the rows of its run do
# not back, rows it does not account for, and a malformed or inconsistent row
# all yield no blocks.
#
# expect_teardown_refused WHY MSG FULL_ROWS VERDICT [EXTRA_ROW]: the fixture is
# the two 8-process rounds above, FULL_ROWS (512-process round lines,
# '|'-separated), an optional EXTRA_ROW, then VERDICT.
B8="teardown-span: procs=8 round=0 samples=31 min_ns=2200 p50_ns=2400 p99_ns=2600 max_ns=4100|teardown-span: procs=8 round=1 samples=31 min_ns=2200 p50_ns=2300 p99_ns=2500 max_ns=3900"
F512="teardown-span: procs=512 round=0 samples=31 min_ns=2500 p50_ns=2500 p99_ns=2900 max_ns=4700|teardown-span: procs=512 round=1 samples=31 min_ns=2500 p50_ns=2600 p99_ns=2700 max_ns=5700"
F4000="teardown-span: procs=512 round=0 samples=31 min_ns=3900 p50_ns=4000 p99_ns=4400 max_ns=4700"
expect_teardown_refused()
{
    why=$1 msg=$2 full=$3 line=$4 extra=${5:-}
    printf '%s|%s|%s|%s' "$B8" "$full" "$extra" "$line" | tr '|' '\n' | grep -v '^$' \
        >"$tmp/teardown-bad.log" || :
    # shellcheck disable=SC2086
    if "${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" --teardown-log \
        "$tmp/teardown-bad.log" $COMMON >"$tmp/out" 2>"$tmp/err"; then
        echo "rt-trace-budget-test: teardown $why was accepted" >&2
        exit 1
    fi
    if [ -s "$tmp/out" ] || ! grep -qF -- "$msg" "$tmp/err"; then
        cat "$tmp/err" >&2
        echo "rt-trace-budget-test: teardown $why: partial output or no '$msg'" >&2
        exit 1
    fi
}
GOOD="teardown-span: base_procs=8 base_p50_ns=2300 full_procs=512 full_p50_ns=2500 ratio_x1000=1086 limit_x1000=1200"
expect_teardown_refused "without a verdict" "no teardown-span verdict line" "$F512" ""
expect_teardown_refused "with a loosened limit" "applied limit_x1000=2000, not 1200" "$F4000" \
    "teardown-span: base_procs=8 base_p50_ns=2300 full_procs=512 full_p50_ns=4000 ratio_x1000=1739 limit_x1000=2000"
expect_teardown_refused "with a misreported ratio" "ratio_x1000=1086 does not follow" "$F4000" \
    "teardown-span: base_procs=8 base_p50_ns=2300 full_procs=512 full_p50_ns=4000 ratio_x1000=1086 limit_x1000=1200"
expect_teardown_refused "over the limit" "ratio_x1000=1739 over the limit 1200" "$F4000" \
    "teardown-span: base_procs=8 base_p50_ns=2300 full_procs=512 full_p50_ns=4000 ratio_x1000=1739 limit_x1000=1200"
expect_teardown_refused "with a base median the rows do not give" \
    "base_p50_ns=2200 is not the lowest round median 2300 at procs=8" "$F512" \
    "teardown-span: base_procs=8 base_p50_ns=2200 full_procs=512 full_p50_ns=2500 ratio_x1000=1136 limit_x1000=1200"
expect_teardown_refused "with a full median the rows do not give" \
    "full_p50_ns=2400 is not the lowest round median 2500 at procs=512" "$F512" \
    "teardown-span: base_procs=8 base_p50_ns=2300 full_procs=512 full_p50_ns=2400 ratio_x1000=1043 limit_x1000=1200"
expect_teardown_refused "with a full count that has no rows" \
    "full_procs=600 has no round rows" "$F512" \
    "teardown-span: base_procs=8 base_p50_ns=2300 full_procs=600 full_p50_ns=2500 ratio_x1000=1086 limit_x1000=1200"
expect_teardown_refused "with no rows for its run" "base_procs=8 has no round rows" "" \
    "$GOOD" "$GOOD"
expect_teardown_refused "with rows the verdict does not name" \
    "round rows at procs=64 are not in the verdict" "$F512" "$GOOD" \
    "teardown-span: procs=64 round=0 samples=31 min_ns=2200 p50_ns=2300 p99_ns=2400 max_ns=2500"
expect_teardown_refused "with an inconsistent row" \
    "inconsistent teardown-span round at procs=512" "$F512" "$GOOD" \
    "teardown-span: procs=512 round=2 samples=31 min_ns=2500 p50_ns=2900 p99_ns=2600 max_ns=5700"
expect_teardown_refused "with a malformed row" "malformed teardown-span round line" "$F512" \
    "$GOOD" "teardown-span: procs=512 round=2 samples=31 p50_ns=2500"

# The interrupt-release run is judged as the gated-channel run is, and a log
# without it yields no blocks even when the revoke run is sound.
#
# expect_irq_refused WHY MSG ROWS: the good gated-channel run above, then ROWS
# ('|'-separated lines).
G="$B8|$F512|$GOOD"
IB0="teardown-span: interrupt_release attached=0 round=0 samples=31 min_ns=3100 p50_ns=3400 p99_ns=3900 max_ns=6100|teardown-span: interrupt_release attached=0 round=1 samples=31 min_ns=3100 p50_ns=3300 p99_ns=3800 max_ns=5200"
IF256="teardown-span: interrupt_release attached=256 round=0 samples=31 min_ns=3200 p50_ns=3500 p99_ns=4100 max_ns=6900"
IF9000="teardown-span: interrupt_release attached=256 round=0 samples=31 min_ns=8900 p50_ns=9000 p99_ns=9100 max_ns=9200"
IGOOD="teardown-span: interrupt_release_scale base_attached=0 base_p50_ns=3300 full_attached=256 full_p50_ns=3500 sources=8 per_source=32 ratio_x1000=1060 limit_x1000=2000"
expect_irq_refused()
{
    why=$1 msg=$2 rows=$3
    printf '%s|%s' "$G" "$rows" | tr '|' '\n' | grep -v '^$' >"$tmp/teardown-bad.log" || :
    # shellcheck disable=SC2086
    if "${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" --teardown-log \
        "$tmp/teardown-bad.log" $COMMON >"$tmp/out" 2>"$tmp/err"; then
        echo "rt-trace-budget-test: interrupt release $why was accepted" >&2
        exit 1
    fi
    if [ -s "$tmp/out" ] || ! grep -qF -- "$msg" "$tmp/err"; then
        cat "$tmp/err" >&2
        echo "rt-trace-budget-test: interrupt release $why: partial output or no '$msg'" >&2
        exit 1
    fi
}
expect_irq_refused "absent" "no interrupt_release_scale verdict line" ""
expect_irq_refused "without rows" "base_attached=0 has no round rows" "$IGOOD"
expect_irq_refused "with a loosened limit" "applied limit_x1000=3000, not 2000" \
    "$IB0|$IF9000|teardown-span: interrupt_release_scale base_attached=0 base_p50_ns=3300 full_attached=256 full_p50_ns=9000 sources=8 per_source=32 ratio_x1000=2727 limit_x1000=3000"
expect_irq_refused "over the limit" "ratio_x1000=2727 over the limit 2000" \
    "$IB0|$IF9000|teardown-span: interrupt_release_scale base_attached=0 base_p50_ns=3300 full_attached=256 full_p50_ns=9000 sources=8 per_source=32 ratio_x1000=2727 limit_x1000=2000"
expect_irq_refused "with a misreported ratio" "ratio_x1000=1000 does not follow" \
    "$IB0|$IF256|teardown-span: interrupt_release_scale base_attached=0 base_p50_ns=3300 full_attached=256 full_p50_ns=3500 sources=8 per_source=32 ratio_x1000=1000 limit_x1000=2000"
expect_irq_refused "with a base median the rows do not give" \
    "base_p50_ns=3400 is not the lowest round median 3300 at attached=0" \
    "$IB0|$IF256|teardown-span: interrupt_release_scale base_attached=0 base_p50_ns=3400 full_attached=256 full_p50_ns=3500 sources=8 per_source=32 ratio_x1000=1029 limit_x1000=2000"
expect_irq_refused "with a thinner fill" "fill base_attached=0 full_attached=128" \
    "$IB0|teardown-span: interrupt_release attached=128 round=0 samples=31 min_ns=3200 p50_ns=3500 p99_ns=4100 max_ns=6900|teardown-span: interrupt_release_scale base_attached=0 base_p50_ns=3300 full_attached=128 full_p50_ns=3500 sources=4 per_source=32 ratio_x1000=1060 limit_x1000=2000"
expect_irq_refused "with a base that is not empty" "fill base_attached=8" \
    "teardown-span: interrupt_release attached=8 round=0 samples=31 min_ns=3100 p50_ns=3300 p99_ns=3800 max_ns=5200|$IF256|teardown-span: interrupt_release_scale base_attached=8 base_p50_ns=3300 full_attached=256 full_p50_ns=3500 sources=8 per_source=32 ratio_x1000=1060 limit_x1000=2000"
expect_irq_refused "with rows the verdict does not name" \
    "round rows at attached=64 are not in the verdict" \
    "$IB0|$IF256|teardown-span: interrupt_release attached=64 round=0 samples=31 min_ns=3200 p50_ns=3500 p99_ns=4100 max_ns=6900|$IGOOD"
expect_irq_refused "with an inconsistent row" \
    "inconsistent interrupt_release round at attached=256" \
    "$IB0|$IF256|teardown-span: interrupt_release attached=256 round=1 samples=31 min_ns=3200 p50_ns=4200 p99_ns=4000 max_ns=6900|$IGOOD"
expect_irq_refused "with a malformed row" "malformed interrupt_release round line" \
    "$IB0|$IF256|teardown-span: interrupt_release attached=256 round=1 samples=31 p50_ns=3500|$IGOOD"
# neither a sched CSV nor a teardown log is a usage error
# shellcheck disable=SC2086
expect_refused_early()
{
    if "${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" $COMMON >/dev/null 2>"$tmp/err"; then
        echo "rt-trace-budget-test: no input was accepted" >&2
        exit 1
    fi
    grep -q 'give a sched CSV, --teardown-log or --pte-span-log' "$tmp/err"
}
expect_refused_early

# fail closed: an fs/net/host row without its own option is refused, and
# another class's option is never borrowed.
expect_refused()
{
    why=$1; shift
    if "${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" "$@" >"$tmp/out" 2>"$tmp/err"; then
        echo "rt-trace-budget-test: $why was accepted" >&2
        exit 1
    fi
    if [ -s "$tmp/out" ]; then
        echo "rt-trace-budget-test: $why left partial output" >&2
        exit 1
    fi
}
# shellcheck disable=SC2086
{
expect_refused "mixed run missing --platform-net" "$tmp/mixed.csv" $COMMON \
    --platform-fs "$FS"
grep -q 'needs --platform-net' "$tmp/err"
expect_refused "mixed run missing --platform-fs" "$tmp/mixed.csv" $COMMON \
    --platform-net "$NET" --platform-host "qemu-only PB-TIMER-RDTIME"
grep -q 'needs --platform-fs' "$tmp/err"
# a net row never borrows the fs citation
expect_refused "net row borrowing --platform-fs" "$tmp/sched.csv" $COMMON \
    --platform-fs "$FS"
grep -q 'needs --platform-net' "$tmp/err"
# each known LKL mode alone is refused without its own class option
for m in fs-rt:fs net-blocked:net net-revoke:net; do
    printf 'measure_summary,mode,count,min_ns,p50_ns,p99_ns,max_ns\nmeasure_summary,%s,1,1,1,1,1\n' \
        "${m%%:*}" >"$tmp/one.csv"
    expect_refused "${m%%:*} without --platform-${m#*:}" "$tmp/one.csv" $COMMON
    grep -q "needs --platform-${m#*:}" "$tmp/err"
done
}
printf 'measure_summary,mode,count,min_ns,p50_ns,p99_ns,max_ns\nmeasure_summary,mystery,1,1,1,1,1\n' \
    >"$tmp/unknown.csv"
# shellcheck disable=SC2086
expect_refused "unclassified row class" "$tmp/unknown.csv" $COMMON \
    --platform-fs "$FS" --platform-net "$NET" \
    --platform-host "qemu-only PB-TIMER-RDTIME"
grep -q "mode 'mystery' has no platform contract" "$tmp/err"
# irq is not a measure_summary class, so an irq-named mode is just unknown
printf 'measure_summary,mode,count,min_ns,p50_ns,p99_ns,max_ns\nmeasure_summary,irq,1,1,1,1,1\n' \
    >"$tmp/irq.csv"
# shellcheck disable=SC2086
expect_refused "irq mode" "$tmp/irq.csv" $COMMON --platform-fs "$FS" --platform-net "$NET" \
    --platform-host "qemu-only PB-TIMER-RDTIME"
grep -q "mode 'irq' has no platform contract" "$tmp/err"
# the retired --platform-irq option is rejected, and abbreviations are not
# accepted for the real options
# shellcheck disable=SC2086
expect_refused "--platform-irq" "$tmp/kcall.csv" $COMMON --platform-irq "$FS"
# shellcheck disable=SC2086
expect_refused "abbreviated --platform-f" "$tmp/kcall.csv" $COMMON --platform-f "$FS"
# shellcheck disable=SC2086
expect_refused "abbreviated --comm" "$tmp/kcall.csv" --comm c --config-hash sha256:abc \
    --target t --opensbi o --kernel-git-sha s --date 2026-07-07
# an unclassified row among good ones still fails the whole run, with no output
printf 'measure_summary,mode,count,min_ns,p50_ns,p99_ns,max_ns\nmeasure_summary,kcall_x,1,1,1,1,1\nmeasure_summary,mystery,1,1,1,1,1\n' \
    >"$tmp/unknown2.csv"
# shellcheck disable=SC2086
expect_refused "unclassified row after a good one" "$tmp/unknown2.csv" $COMMON
# the retired --platform option is gone, not silently accepted
# shellcheck disable=SC2086
expect_refused "retired --platform" "$tmp/kcall.csv" $COMMON --platform "$FS"
# generated blocks cannot claim production through any class option
for cls in fs net host; do
    # shellcheck disable=SC2086
    expect_refused "production --platform-$cls" "$tmp/kcall.csv" $COMMON \
        --platform-$cls "production PB-ICACHE-FENCEI"
    grep -q -- "--platform-$cls: generated blocks" "$tmp/err"
done
# shellcheck disable=SC2086
expect_refused "malformed --platform-fs" "$tmp/kcall.csv" $COMMON --platform-fs "qemu-only"

printf 'event,count\nstate_running,1\n' >"$tmp/empty.csv"
# shellcheck disable=SC2086
expect_refused "empty input without --allow-empty" "$tmp/empty.csv" $COMMON
grep -q 'no measure_summary rows found' "$tmp/err"
# shellcheck disable=SC2086
"${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" "$tmp/empty.csv" --allow-empty $COMMON \
    >/dev/null 2>&1

cat >"$tmp/over.md" <<'MD'
```rt-budget
class: over budget fixture
command: fixture
config-hash: sha256:abc
target: qemu
platform: qemu-only PB-TIMER-RDTIME
opensbi: test
kernel-git-sha: testsha
date: 2026-07-07
samples: 1
max-ns: 500
p99-ns: 450
budget-ns: 400
histogram-artifact: fixture.csv
```
MD
if "${PYTHON:-python3}" "$root/scripts/rt-budgets-check.py" "$tmp/over.md" >/dev/null 2>&1; then
    echo "rt-trace-budget-test: over-budget block passed" >&2
    exit 1
fi
"${PYTHON:-python3}" "$root/scripts/rt-budgets-check.py" --schema-only "$tmp/over.md"

# Validate both scoped rounds and their totals. UNMAP wakes cannot satisfy MAP.
pte_round="start=134217728 map_next=201326592 unmap_next=201326592 map_calls=32 map_max_ns=9000 unmap_calls=32 unmap_max_ns=7000 reserve_holds=32 reserve_max_ns=600 reserve_max_len=2097152 longest_len=2097152 map_deadlines=150 map_wakes_inside=2 map_wake_max_ns=40000 unmap_deadlines=20 unmap_wake_max_ns=60000"
cat >"$tmp/pte.log" <<EOF
pte-span: round=0 $pte_round
pte-span: round=1 $pte_round
pte-span: system_calls=128 longest_len=2097152 max_op=1 max_len=2097152 max_ns=9000 explicit_prealloc_calls=0 explicit_prealloc_max_ns=0
pte-span: rounds=2 map_calls=64 map_bytes=134217728 map_max_ns=9000 unmap_calls=64 unmap_max_ns=7000 reserve_holds=64 reserve_max_ns=600 reserve_max_len=2097152 longest_len=2097152 limit_len=2097152 map_deadlines=300 map_wakes_inside=4 map_wake_max_ns=40000 budget_ns=30000000
pte-span: PASS
EOF
# shellcheck disable=SC2086
"${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" --pte-span-log "$tmp/pte.log" $COMMON \
    >"$tmp/pte.md"
"${PYTHON:-python3}" "$root/scripts/rt-budgets-check.py" "$tmp/pte.md"
test "$(grep -c '^```rt-budget$' "$tmp/pte.md")" = 4
grep -q '^budget-ns: 30000000$' "$tmp/pte.md"
test "$(grep -A11 'class: pte span, as_slock hold of one MAP call, 64 MiB mmap' "$tmp/pte.md" |
        grep -E '^(platform|samples|p99-ns|max-ns): ' | tr '\n' ' ')" = \
    "platform: qemu-only PB-TIMER-RDTIME samples: 64 max-ns: 9000 p99-ns: 9000 "
# Serial whitespace and measured sub-tick holds are valid.
sed -e 's/map_max_ns=[0-9]*/map_max_ns=0/g' -e 's/reserve_max_ns=[0-9]*/reserve_max_ns=0/g' \
    "$tmp/pte.log" | awk '{printf "%s  \r\n", $0}' >"$tmp/pte-zero.log"
# shellcheck disable=SC2086
"${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" --pte-span-log "$tmp/pte-zero.log" $COMMON \
    >"$tmp/pte-zero.md"
"${PYTHON:-python3}" "$root/scripts/rt-budgets-check.py" "$tmp/pte-zero.md"
# A round with no wake inside the mapping is valid while another round has one.
sed -e '1s/map_wakes_inside=2/map_wakes_inside=0/' \
    -e 's/map_wakes_inside=4/map_wakes_inside=2/' "$tmp/pte.log" >"$tmp/pte-one.log"
# shellcheck disable=SC2086
"${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" --pte-span-log "$tmp/pte-one.log" $COMMON \
    >"$tmp/pte-one.md"
"${PYTHON:-python3}" "$root/scripts/rt-budgets-check.py" "$tmp/pte-one.md"
for bad in "/system_calls=/d" \
           "/system_calls=/s/longest_len=2097152/longest_len=4194304/" \
           "s/longest_len=2097152/longest_len=2101248/" \
           "s/limit_len=2097152/limit_len=4194304/" \
           "s/map_bytes=134217728/map_bytes=134213632/" \
           "1s/map_next=201326592/map_next=201322496/" \
           "1s/map_wakes_inside=2/map_wakes_inside=0/" \
           "s/map_wakes_inside=[0-9]*/map_wakes_inside=0/" \
           "s/map_wake_max_ns=40000/map_wake_max_ns=30000001/" \
           "s/budget_ns=30000000/budget_ns=40000000/" \
           "s/reserve_holds=[0-9]*/reserve_holds=0/" \
           "s/reserve_max_len=2097152/reserve_max_len=4194304/" \
           "s/unmap_calls=64/unmap_calls=0/" \
           "1d" \
           "s/^pte-span: PASS$/pte-span: FAIL/"; do
    sed "$bad" "$tmp/pte.log" >"$tmp/pte-bad.log"
    # shellcheck disable=SC2086
    if "${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" --pte-span-log "$tmp/pte-bad.log" \
        $COMMON >/dev/null 2>&1; then
        echo "rt-trace-budget-test: pte-span verdict passed with $bad" >&2
        exit 1
    fi
done

# An archived combined wake maximum can be exported, but only scoped MAP
# samples carry a wake budget for the current rt-check-instr runner.
legacy="pte-span: rounds=2 map_calls=64 map_bytes=134217728 map_max_ns=9000 unmap_calls=64 unmap_max_ns=7000 prealloc_calls=1 prealloc_max_ns=150 longest_len=2097152 limit_len=2097152 wakes=300 wake_late_max_ns=50000000"
printf '%s\npte-span: PASS\n' "$legacy" >"$tmp/legacy.log"
pte_export() {
    # shellcheck disable=SC2086
    "${PYTHON:-python3}" "$root/scripts/rt-trace-budget.py" --pte-span-log "$@" $COMMON
}
pte_export "$tmp/legacy.log" >"$tmp/legacy.md"
"${PYTHON:-python3}" "$root/scripts/rt-budgets-check.py" "$tmp/legacy.md"
grep -Fxq 'class: pte span, as_slock hold of one PREALLOC call' "$tmp/legacy.md"
grep -Fxq 'class: pte span, 1 ms waker lateness over a 64 MiB mmap, munmap' "$tmp/legacy.md"
if grep -q '^budget-ns:' "$tmp/legacy.md"; then exit 1; fi
if pte_export "$tmp/legacy.log" --require-scoped-pte >"$tmp/rejected.md" 2>"$tmp/err"; then exit 1; fi
test ! -s "$tmp/rejected.md"
grep -q 'cannot satisfy the scoped MAP gate' "$tmp/err"
for last in 'RTMux rt-check: pte-span' 'pte-span: round=0 truncated' \
            'pte-span: phase=map round=0' 'pte-span: SKIP counters unavailable' \
            'pte-span: FAIL round=0' 'pte-span:'; do
    { cat "$tmp/pte.log"; echo "$last"; } >"$tmp/stale.log"
    if pte_export "$tmp/stale.log" >"$tmp/rejected.md" 2>"$tmp/err"; then
        echo "rt-trace-budget-test: accepted a stale PASS before $last" >&2
        exit 1
    fi
    test ! -s "$tmp/rejected.md"
done
{ cat "$tmp/legacy.log"; echo 'pte-span: round=0 truncated'; cat "$tmp/pte.log"; } >"$tmp/retry.log"
pte_export "$tmp/retry.log" >"$tmp/retry.md"
# Histogram paths identify the two inputs; every other field must agree.
sed '/^histogram-artifact:/d' "$tmp/retry.md" >"$tmp/retry-fields"
sed '/^histogram-artifact:/d' "$tmp/pte.md" >"$tmp/pte-fields"
cmp "$tmp/retry-fields" "$tmp/pte-fields"

# Short standalone captures still export. The standard runner needs five
# complete, disjoint ranges regardless of what the totals line claims.
if pte_export "$tmp/pte.log" --require-scoped-pte >"$tmp/rejected.md" 2>"$tmp/err"; then exit 1; fi
grep -q 'requires five complete MAP rounds' "$tmp/err"
{
    for n in 0 1 2 3 4; do
        start=$((134217728 + n * 67108864))
        end=$((start + 67108864))
        echo "pte-span: round=$n $pte_round" |
            sed "s/start=134217728/start=$start/;s/next=201326592/next=$end/g"
    done
    cat <<'EOF'
pte-span: system_calls=320 longest_len=2097152 max_op=1 max_len=2097152 max_ns=9000 explicit_prealloc_calls=0 explicit_prealloc_max_ns=0
pte-span: rounds=5 map_calls=160 map_bytes=335544320 map_max_ns=9000 unmap_calls=160 unmap_max_ns=7000 reserve_holds=160 reserve_max_ns=600 reserve_max_len=2097152 longest_len=2097152 limit_len=2097152 map_deadlines=750 map_wakes_inside=10 map_wake_max_ns=40000 budget_ns=30000000
pte-span: PASS
EOF
} >"$tmp/standard.log"
pte_export "$tmp/standard.log" --require-scoped-pte >"$tmp/standard.md"
sed '2s/start=201326592/start=134217728/;2s/next=268435456/next=201326592/g' "$tmp/standard.log" >"$tmp/overlap.log"
if pte_export "$tmp/overlap.log" --require-scoped-pte >"$tmp/rejected.md" 2>"$tmp/err"; then exit 1; fi
test ! -s "$tmp/rejected.md"
grep -q 'MAP ranges overlap' "$tmp/err"

echo "rt-trace-budget-test: PASS"
