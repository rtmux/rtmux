#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# soak-check-test.sh: scripts/soak-check.py passes the captured census of a
# soak (tests/soak/pass.log) and fails each mutation below with its own reason:
# a series that grows, over the run, over one rolling window (a plateau the
# whole-run fit misses) or lap over lap; a reset, warm-up included; a spike over
# its band; a constant level at the wrong value; a missed deadline; a census
# read failure (/proc unreadable); a missing, late or out-of-order sample, the
# first one missing, or a last one not at the workload's exit; time going back;
# a series never sampled; a warm-up that swallows the run; fewer laps or less
# time than asked for; a failed lap; an allocation failure; a loader-context
# failure outside the vfs cases' window, a window short of its count or a lap
# without its window; a refused census priority; no lateness line; a census
# interval too long for a rolling window; FATAL and allocation-failure lines
# that mention a census; a lasting loss of a page of the largest free run; a
# fit left with too few samples in the laps; and a soak that did not finish. A step at the workload's exit, and a
# kill-busy MAP's 64 MiB dip in the largest free run, pass.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
log="$root/tests/soak/pass.log"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

# PYTHON is the Makefile's interpreter, python3 when run by hand.
check() { "${PYTHON:-python3}" "$root/scripts/soak-check.py" "$1"; }

if ! check "$log" >/dev/null; then
    check "$log" >&2 || true
    echo "soak-check-test: the captured log fails" >&2
    exit 1
fi

# expect_fail NAME REASON [NOT]: the mutated $tmp/m.log must fail, saying
# REASON (a fixed string), and not matching NOT (an extended regular
# expression: the rules the mutation must slip past).
expect_fail() {
    if check "$tmp/m.log" >/dev/null 2>"$tmp/err"; then
        echo "soak-check-test: $1 passed" >&2
        exit 1
    fi
    grep -qF -- "$2" "$tmp/err" || {
        cat "$tmp/err" >&2
        echo "soak-check-test: $1 failed without '$2'" >&2
        exit 1
    }
    if [ -n "${3:-}" ] && grep -qE -- "$3" "$tmp/err"; then
        cat "$tmp/err" >&2
        echo "soak-check-test: $1 also failed '$3', which it must slip past" >&2
        exit 1
    fi
    echo "soak-check-test: ok   $1 fails"
}

# mutate NAME REASON PYTHON: PYTHON edits the census of sample k (an int) in
# place through s (a dict of the sample's series) and n (the number of
# samples); lap is the lap running (0 before the first, None after the last);
# the row of series x is tol[x] (its level row if it has one: "warm", "value",
# "band", "trend", "window", "lap"), the doc's settings cfg ("window_min",
# "loader_per_window"); s["_drop"] = 1 drops the sample.
mutate() {
    "${PYTHON:-python3}" - "$log" "$tmp/m.log" "$root" "$3" <<'EOF'
import importlib.util, re, sys
src, dst, root, code = sys.argv[1:]
doc = root + "/docs/kstats.md"
spec = importlib.util.spec_from_file_location("sc", root + "/scripts/soak-check.py")
sc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sc)
rows, cfg, _ = sc.load_tolerances(doc)
tol = {r["series"]: r for r in sorted(rows, key=lambda r: r["kind"] == "level")}
lines = open(src, encoding="utf-8").read().split("\n")
n = sum(1 for l in lines if l.startswith("census sample="))
out, k, lap, st = [], 0, 0, {}
for line in lines:
    m = re.match(r"lap=([0-9]+) BEGIN$", line)
    if m:
        lap = int(m.group(1))
    if line.startswith("laps="):
        lap = None
    if line.startswith("census sample="):
        s = dict(re.findall(r"([a-z][a-z0-9_.]*)=(-?[0-9]+)", line))
        s = {key: int(v) for key, v in s.items()}
        exec(code, {"s": s, "k": k, "n": n, "tol": tol, "cfg": cfg, "lap": lap, "st": st})
        k += 1
        if s.get("_drop"):
            continue
        line = "census " + " ".join(f"{key}={v}" for key, v in s.items())
    out.append(line)
open(dst, "w", encoding="utf-8").write("\n".join(out))
EOF
    expect_fail "$1" "$2" "${4:-}"
}

# sedit NAME REASON SED-SCRIPT
sedit() {
    sed "$3" "$log" >"$tmp/m.log"
    expect_fail "$1" "$2"
}

# sub_first NAME REASON ERE REPL: awk's sub(ERE, REPL) on the first line
# matching ERE only (the portable form of GNU sed's 0,/re/).
sub_first() {
    awk -v re="$3" -v repl="$4" '!done && $0 ~ re { sub(re, repl); done = 1 } { print }' \
        "$log" >"$tmp/m.log"
    expect_fail "$1" "$2"
}

# A ramp that keeps every sample inside the band of soul.thread.used but rises
# at three times its trend tolerance: only the fit catches it.
mutate "a growing series" "soul.thread.used: fitted trend" '
x = tol["soul.thread.used"]
t_h = s["t_ms"] / 3600000.0
s["soul.thread.used"] += int(3 * x["trend"] * t_h)
s["thread.live"] += int(3 * x["trend"] * t_h)'
# One sample of soul.connect.used, a series with a trend and a per-lap limit
# too, over its band: the band catches it, and neither the whole-run fit nor
# the lap minima move. (A rolling window holds a few samples, so its fit may.)
mutate "a spike over the band (with a trend)" "over the band" '
if k == n // 2: s["soul.connect.used"] += 2 * int(tol["soul.connect.used"]["band"]) + 1' \
    "soul.connect.used: (fitted trend|lap minima)"
mutate "a counter reset" "kheap.allocs: " '
if k == n // 2: s["kheap.allocs"] = 0'
mutate "a level reset" "pa.free_bytes: " '
if k == n - 3: s["pa.free_bytes"] = 0'
mutate "a spike over the band" "over the band" '
if k == n - 2: s["roottask.heap_used"] += 2 * int(tol["roottask.heap_used"]["band"]) + 4096'
mutate "a missed deadline (census)" "crit.misses: 1" '
if k == n - 1: s["crit.misses"] = 1'
sedit "a missed deadline (task)" "1 deadlines missed" \
    '/^critical-task phase=continuing/s/ misses=0 / misses=1 /'
sedit "a missed deadline (end)" "end line misses=1" \
    '/^census end /s/ misses=0 / misses=1 /'
mutate "a missing sample" "a sample is missing" '
if k == n // 2: s["_drop"] = 1'
mutate "a late sample" "between samples" '
if k >= n // 2: s["t_ms"] += 120000'
mutate "a series never sampled" "fd.total: missing from" '
s.pop("fd.total")'
mutate "a series missing once" "cpiofs.ocbs: missing from 1 of" '
if k == 3: s.pop("cpiofs.ocbs")'
mutate "a stalled critical task" "crit.periods: " '
if k == n - 1: s["crit.periods"] = 0'
mutate "a slow census" "census.ns: " '
if k == 1: s["census.ns"] = 10 ** 12'
mutate "a warm-up that swallows the run" "the fit needs" '
s["t_ms"] //= 10'
mutate "a backwards timestamp" "is not after sample" '
if k == n // 2: s["t_ms"] -= 90000'
sedit "fewer laps than asked" "8 laps ran, 9 asked for" \
    's/^census begin seconds=0 laps=8 /census begin seconds=0 laps=9 /'
sedit "a soak that ended early" "3600 s asked for" \
    's/^census begin seconds=0 laps=8 /census begin seconds=3600 laps=0 /'
sedit "a failed lap" "lap 2: BEGIN FAIL" 's/^lap=2 PASS$/lap=2 FAIL/'
sedit "an allocation failure" "allocation failure (roottask arena exhausted)" \
    '$a\
RT:W nomem: spawn message failed for 4096 bytes (failure 1): arena 1048576 used 1048576'
mutate "a /proc failure" "a negative count" '
if k == n // 2:
    s["proc.count"] = s["fd.total"] = -1
    s["census.errors"] = 1'
mutate "a census error" "census.errors: 1" '
if k == n // 2: s["census.errors"] = 1'
mutate "a missing first sample" "not 0: it is missing" '
s["sample"] -= 1
if k == 0: s["_drop"] = 1'
# A leak that grows for the first four minutes after the warm-up and then
# stays: inside the band, missed by the whole-run fit (most pairs of samples
# are on the plateau), caught by a rolling window that holds the ramp.
mutate "a plateau leak" "minute window from" '
x = tol["kheap.used_bytes"]
w0, ramp = x["warm"] * 60000, 240000
h = 2 * x["window"] * cfg["window_min"] / 60
s["kheap.used_bytes"] += int(h * min(max(s["t_ms"] - w0, 0), ramp) / ramp)' \
    "kheap.used_bytes: fitted trend"
# The last sample, taken as the workload exited, sees its memory go at once. A
# step there, in a window that also holds one transient dip, tilts a fit of a
# census a minute (CI's pa.free_bytes, 2026-12-04); no fit may read it.
"${PYTHON:-python3}" - "$root/scripts/soak-check.py" <<'EOF'
import importlib.util, sys
spec = importlib.util.spec_from_file_location("sc", sys.argv[1])
sc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sc)
row = {"series": "x", "kind": "level", "warm": 0, "value": None, "band": 100,
       "trend": 20, "window": 20, "lap": None}
samples = [{"sample": i, "t_ms": i * 60000, "x": -60 if i == 13 else (0, -4, 0, -3)[i % 4],
            "_lap": 1} for i in range(21)]
samples.append({"sample": 21, "t_ms": 21 * 60000 - 5000, "x": 30, "_lap": None})
problems = []
sc.check_series(samples, row, {"window_min": 10}, 60000, problems, [])
# The whole-run fit of a short run: soul.channel.used of the instruction-count
# proxy (Actions run 47312507679), its last sample one channel down at the exit;
# with that sample the fit read -4.6/h against a Trend of 0.
chan = [16, 18, 21, 17, 17, 20, 18, 19, 17, 17, 18, 17, 19, 17, 17, 17, 17, 17,
        17, 17, 18, 16]
samples = [{"sample": i, "t_ms": i * 60000, "x": v,
            "_lap": 0 if i == 0 else None if i == len(chan) - 1 else 1}
           for i, v in enumerate(chan)]
samples[-1]["t_ms"] = 1216000
row = {"series": "x", "kind": "level", "warm": 5, "value": None, "band": 18,
       "trend": 0, "window": None, "lap": None}
sc.check_series(samples, row, {"window_min": 10}, 60000, problems, [])
if problems:
    sys.exit("soak-check-test: a step at the workload's exit failed: " + problems[0])
EOF
echo "soak-check-test: ok   a step at the workload's exit passes"
# Ten samples after the warm-up, but two of them outside the laps (the first,
# before the workload, and the last, at its exit): too few for a fit.
"${PYTHON:-python3}" - "$root/scripts/soak-check.py" <<'EOF'
import importlib.util, sys
spec = importlib.util.spec_from_file_location("sc", sys.argv[1])
sc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sc)
samples = [{"sample": i, "t_ms": i * 60000, "x": 0,
            "_lap": 0 if i == 0 else None if i == 9 else 1} for i in range(10)]
row = {"series": "x", "kind": "level", "warm": 0, "value": None, "band": 1,
       "trend": 1, "window": None, "lap": None}
problems = []
sc.check_series(samples, row, {"window_min": 10}, 60000, problems, [])
if not any("8 of them in the laps" in p for p in problems):
    sys.exit("soak-check-test: a fit of 8 lap samples passed: " + str(problems))
EOF
echo "soak-check-test: ok   a fit of too few lap samples fails"
# A page off the largest free run that stays, far inside the band (which
# passes a kill-busy MAP's 64 MiB dip): the zero-slope fits catch it.
mutate "a lasting fragmentation" "pa.largest_free_run: " '
if lap is not None and k >= n // 2: s["pa.largest_free_run"] -= 4096' "over the band"
# The dip itself, a census inside a kill-busy MAP: the band passes it.
sed '/^census sample=20 /s/pa\.largest_free_run=[0-9]*/pa.largest_free_run=55537664/' \
    "$log" >"$tmp/m.log"
if ! grep -q 'largest_free_run=55537664' "$tmp/m.log" || ! check "$tmp/m.log" >/dev/null 2>"$tmp/err"; then
    cat "$tmp/err" >&2
    echo "soak-check-test: a kill-busy MAP's dip failed" >&2
    exit 1
fi
echo "soak-check-test: ok   a kill-busy MAP's dip passes"
mutate "a per-lap growth" "over the per-lap limit" '
x = tol["soul.thread.used"]
grow = int(3 * abs(x["lap"])) * (lap if lap is not None else 9)
s["soul.thread.used"] += grow
s["thread.live"] += grow'
# The system losing free memory lap after lap at twice the lap-end limit,
# 2 x 150000 bytes, too little for the band or the whole-run trend to see in
# eight laps.
"${PYTHON:-python3}" - "$log" "$tmp/m.log" "$root" <<'EOF2'
import importlib.util, re, sys
src, dst, root = sys.argv[1:]
spec = importlib.util.spec_from_file_location("sc", root + "/scripts/soak-check.py")
sc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sc)
rows = sc.load_tolerances(root + "/docs/kstats.md")[0]
limit = [r["lap"] for r in rows if r["series"] == "pa.free_bytes" and r["kind"] == "lapend"][0]
out = []
for line in open(src, encoding="utf-8").read().split("\n"):
    m = re.match(r"(lap=([0-9]+) suite=\S+ pa\.free_bytes=)([0-9]+)(.*)$", line)
    if m:
        line = f"{m.group(1)}{int(m.group(3)) - int(2 * abs(limit)) * int(m.group(2))}{m.group(4)}"
    out.append(line)
open(dst, "w", encoding="utf-8").write("\n".join(out))
EOF2
expect_fail "a lap-end fall" "pa.free_bytes: the lap-end value moves" "pa.free_bytes: fitted trend"
# One lap's last suite line missing: its baseline would come from an earlier
# point of that lap.
sedit "a lap without its lap-end value" "or taken after different suites" \
    '/^lap=4 suite=kill-busy pa\.free_bytes=/d'
mutate "an unexpected loader failure" "loader-context failures outside" '
if k >= n - 2: s["roottask.loader_context_failures"] += 1'
sub_first "a loader window short of its count" "want exactly" \
    '^loader-share window end failures=[0-9]+' '&000'
# The loader cases never ran: no window and a count that never moves.
sedit "no loader window" "want one in each lap" \
    '/^loader-share window /d; /^census sample=/s/ roottask\.loader_context_failures=[0-9]* / roottask.loader_context_failures=0 /'
sedit "a lap without its loader window" "3:0, want one in each lap" \
    '/^lap=3 BEGIN$/,/^lap=3 PASS$/{/^loader-share window /d;}'
mutate "a wrong constant level" "from the value 0" '
s["soul.sync.used"] = 1'
# A counter that resets while every level series is still warming up.
mutate "a reset in warm-up" "roottask.loader_context_bytes: " '
x = "roottask.loader_context_bytes"
if not st and k > 0 and s[x] > 0 and s["t_ms"] < tol[x]["warm"] * 60000 - 60000:
    s[x], st["done"] = 0, 1'
sedit "a last sample before the workload's exit" "not the one taken as the workload exited" \
    '/^census end /s/ work_t_ms=[0-9]* / work_t_ms=99999999 /'
sedit "a late end line" "within the critical task's stop" \
    '/^census end /s/ t_ms=\([0-9]*\) / t_ms=\19999999 /'
sedit "no lateness line" "no '"'soak critical: lateness'"' line" '/^soak critical: lateness /d'
sedit "a refused census priority" "end line prio_failed=1" \
    '/^census end /s/ prio_failed=0 / prio_failed=1 /'
sedit "a FATAL line" "FATAL" '$a\
[0] FATAL: mark_running process=NULL cpu=1 tid=2 state=1 new=0 type=0'
# A census interval too long for a rolling window to hold its fit's samples.
max=$("${PYTHON:-python3}" "$root/scripts/soak-check.py" --max-interval)
sedit "an interval too long for a window" "the census interval $((max + 1)) s is over $max s" \
    "s/^census begin \(.*\) interval_s=[0-9]* /census begin \1 interval_s=$((max + 1)) /"
# qemu-regress.sh refuses such an interval before it boots anything.
rc=0
"$root/scripts/qemu-regress.sh" --mode soak --minutes 30 --soak-interval $((max + 1)) \
    >/dev/null 2>"$tmp/err" || rc=$?
if [ "$rc" -ne 2 ] || ! grep -qF -- "--soak-interval is at most $max s" "$tmp/err"; then
    cat "$tmp/err" >&2
    echo "soak-check-test: qemu-regress.sh took --soak-interval $((max + 1))" >&2
    exit 1
fi
echo "soak-check-test: ok   qemu-regress.sh refuses --soak-interval $((max + 1))"
# Lines that mention a census are still judged as what they are.
sedit "a FATAL line naming the census" "FATAL" "\$a\\
[1] FATAL: census sample=3 t_ms=0 stalled"
sedit "an allocation failure naming the census" "allocation failure (roottask arena exhausted)" \
    "\$a\\
RT:W nomem: census buffer failed for 1536 bytes (failure 1): arena 1048576 used 1048576"
sedit "no end line" "no '"'census end'"' line" '/^census end /d'
sedit "a failed workload" "end line workload_status=256" \
    '/^census end /s/ workload_status=0 / workload_status=256 /'
echo "soak-check-test: PASS"
