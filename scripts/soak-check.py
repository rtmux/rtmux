#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""soak-check: the verdict on a soak console log.

  soak-check.py [--doc DOC] LOG          the verdict; exit 0 on PASS
  soak-check.py [--doc DOC] --measure LOG [--window MIN] [--every S] [--warmup MIN]
                                          the figures tolerances are set from
  soak-check.py [--doc DOC] --max-interval
                                          the longest census interval, in s, at
                                          which a rolling window holds MIN_FIT
                                          samples (qemu-regress.sh refuses more)

The guest (tests/userland/soak.c) prints a "census sample=..." line every
interval: kernel and roottask resource counts (leak.c leak_census) and the
critical task's counts. The tolerances are the "Soak census tolerances" table of
docs/kstats.md; nothing here hard-codes a series. Each row names a series, its
kind, its warm-up in minutes, and the columns its kind reads:

  level     after the warm-up, no sample is further than Band from the centre:
            Value (a number, or "first", the first post-warm-up sample) or,
            when Value is "-", the median of the post-warm-up samples (a
            spike, a reset or a level that wanders). The Theil-Sen slope (the
            median of the slopes between every pair) of the post-warm-up
            samples the laps saw (not the first, before the workload, nor the
            last, at its exit) is within Trend, units an hour (a leak); so is
            that of every rolling window of WINDOW minutes of them, within
            Window (a leak that grows and then stops, which the whole-run fit
            can pass). Lap: the baseline
            of each lap whose samples all follow the warm-up (its minimum, or
            for a negative limit its maximum) may move in the leak's direction
            by at most |Lap| a lap (the Theil-Sen slope over the laps)
  counter   never decreases from one sample to the next, warm-up included (a
            reset)
  progress  increases from every sample to the next (the critical task runs)
  zero      is 0 in every sample (no missed deadline, no census error)
  ceiling   is at most Band in every sample, warm-up included
  lapend    a value the workload prints after each suite ("lap=N suite=S
            key=value ...", leak.c leak_suite_delta), taken after the last suite
            of each lap: a baseline at the same point of every lap, whatever the
            census's cadence. Lap: the Theil-Sen slope of those values over the
            laps after the first may move in the leak's direction (up for a
            positive limit, down for a negative one) by at most |Lap| a lap

A level fit needs MIN_FIT post-warm-up samples taken in the laps, and half of
all samples and half the run's time past the warm-up, so a warm-up cannot
swallow the run.
Every series is required in every sample: one never sampled fails, and so does
a negative value anywhere (a census read that failed). Samples must be numbered
0..N-1, the first at t_ms=0, none more than GAP_FACTOR intervals after the one
before or out of order; the last taken once the workload had exited and no
later than the critical task's stop allows before the end line, which must
count them all. The log must also show the laps or the time asked for, every lap
passed, the critical task's start, end and lateness lines with no miss, the
vfs cases' marked window once in every lap with exactly the documented number
of loader-context failures inside each and none outside, and no other
allocation failure (ALLOC_FAILURES).

--measure prints, per series, what a tolerance is derived from: when it settled,
the largest deviation from the median after the warm-up, the largest fitted
slope over every window of --window minutes (default 30) resampled every
--every seconds (default 60, the cadence of a real soak) from each offset, and
the per-lap baselines with the largest per-lap slope at that cadence.
"""

import argparse
import re
import statistics
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DOC = ROOT / "docs/kstats.md"
SECTION = "Soak census tolerances"
KINDS = ("level", "counter", "progress", "zero", "ceiling", "lapend")
MIN_FIT = 10
FIT_POINTS = 1000
WINDOW_POINTS = 120  # a rolling window's fit uses at most this many
GAP_FACTOR = 1.5
# The doc's "Rolling windows: N minutes" and "Loader-share window: N failures"
# lines, in the tolerance section.
WINDOW_RX = re.compile(r"^Rolling windows: ([0-9]+) minutes")
LOADER_RX = re.compile(r"^Loader-share window: ([0-9]+) failures")

# Console lines that report an allocation the system could not make. None is
# allowed: the loader-context failures that suite cases provoke on purpose are
# judged on roottask's exact count instead (roottask.loader_context_failures and
# the "loader-share window" lines), since these lines are rate limited.
ALLOC_FAILURES = (
    ("roottask arena exhausted", re.compile(r"\bnomem: ")),
    ("cpiofs OCB limit", re.compile(r"OCB limit reached")),
    ("FP save area", re.compile(r"fpu_souls exhausted")),
)
LOADER_KEY = "roottask.loader_context_failures"
LOADER_WINDOW = re.compile(r"loader-share window (begin|end) failures=(-?[0-9]+)$")
LATENESS = re.compile(r"^soak critical: lateness ")
FATAL = re.compile(r"(?:^|\] )(FATAL|CRASH|hartwatch|liveness)[: ]")
KV = re.compile(r"([a-z][a-z0-9_.]*)=(-?[0-9]+)")
# A census line of the guest (tests/userland/soak.c), which starts its line,
# after a "[n] " console prefix if one is ever put in front of it.
CENSUS = re.compile(r"^(?:\[[0-9]+\] )?census ((?:begin |end |sample=).*)$")


def fail(msg):
    print(f"soak-check: FAIL: {msg}", file=sys.stderr)
    return 1


def load_tolerances(doc):
    """({series, kind, warm, value, band, trend, window, lap} rows, settings,
    errors) from the doc's table and lines."""
    rows, inside, errors, settings = [], False, [], {}
    for line in Path(doc).read_text(encoding="utf-8").splitlines():
        if line.startswith("#"):
            inside = line.lstrip("#").strip() == SECTION
            continue
        if not inside:
            continue
        for key, rx in (("window_min", WINDOW_RX), ("loader_per_window", LOADER_RX)):
            m = rx.match(line)
            if m:
                settings[key] = int(m.group(1))
        if not line.startswith("|") or line.startswith("| ---"):
            continue
        cells = [c.strip().strip("`") for c in line.strip().strip("|").split("|")]
        if cells[0] == "Series":
            continue
        if len(cells) < 8 or cells[1] not in KINDS:
            errors.append(f"bad tolerance row: {line}")
            continue

        def num(c):
            return None if c in ("-", "") else float(c.replace(",", ""))
        try:
            value = cells[3] if cells[3] == "first" else num(cells[3])
            rows.append({"series": cells[0], "kind": cells[1], "warm": num(cells[2]) or 0.0,
                         "value": value, "band": num(cells[4]), "trend": num(cells[5]),
                         "window": num(cells[6]), "lap": num(cells[7])})
        except ValueError:
            errors.append(f"bad number in tolerance row: {line}")
    if not rows:
        errors.append(f"{doc}: no '{SECTION}' table")
    if "window_min" not in settings:
        errors.append(f"{doc}: no 'Rolling windows: N minutes' line in '{SECTION}'")
    if "loader_per_window" not in settings:
        errors.append(f"{doc}: no 'Loader-share window: N failures' line in '{SECTION}'")
    return rows, settings, errors


def read_log(path):
    with open(path, "rb") as f:
        for raw in f:
            yield raw.decode("utf-8", "surrogateescape").rstrip("\r\n").replace("\r", "")


def parse(path):
    """The census and the lines around it. A sample's _lap is the lap running
    when it was taken: 0 before the first, None once the laps are over."""
    log = {"begin": None, "end": None, "samples": [], "crit_start": None,
           "crit_end": None, "lateness": None, "laps": {}, "laps_line": None,
           "alloc": [], "fatal": [], "windows": [], "lapend": {}}
    lap = 0
    for n, line in enumerate(read_log(path), 1):
        # Every line is scanned for these first: a FATAL or allocation-failure
        # line that happens to mention a census is still one.
        for what, rx in ALLOC_FAILURES:
            if rx.search(line):
                log["alloc"].append((n, what, line))
        if FATAL.search(line):
            log["fatal"].append((n, line))
        m = CENSUS.match(line)
        if m:
            body = m.group(1)
            kv = {k: int(v) for k, v in KV.findall(body)}
            if body.startswith("begin "):
                log["begin"] = kv
            elif body.startswith("end "):
                log["end"] = kv
            elif body.startswith("sample="):
                kv["_line"], kv["_lap"] = n, lap
                log["samples"].append(kv)
            continue
        if line.startswith("critical-task phase=start"):
            log["crit_start"] = dict(KV.findall(line))
        elif line.startswith("critical-task phase=continuing"):
            log["crit_end"] = {k: int(v) for k, v in KV.findall(line)}
        elif LATENESS.match(line):
            log["lateness"] = {k: int(v) for k, v in KV.findall(line)}
        m = re.match(r"lap=([0-9]+) suite=(\S+) (pa\.free_bytes=.*)$", line)
        if m:
            # The last such line of a lap wins: the value after its last suite
            # (not its "gauge" lines, which name a pool that moved).
            kv = {k: int(v) for k, v in KV.findall(m.group(3))}
            kv["_suite"] = m.group(2)
            log["lapend"][int(m.group(1))] = kv
        m = re.match(r"lap=([0-9]+) (BEGIN|PASS|FAIL)$", line)
        if m:
            log["laps"].setdefault(int(m.group(1)), []).append(m.group(2))
            lap = int(m.group(1))
        m = re.match(r"laps=([0-9]+) cumulative_failures=([0-9]+)$", line)
        if m:
            log["laps_line"] = (int(m.group(1)), int(m.group(2)))
            lap = None
        m = LOADER_WINDOW.search(line)
        if m:
            log["windows"].append((n, m.group(1), int(m.group(2)), lap))
    return log


def slope_per_hour(points):
    """The Theil-Sen slope of [(t_ms, v)], in units per hour: the median of the
    slopes between every pair of points. A least-squares line would follow the
    suite's transient peaks (a case that holds a hundred threads for a second);
    the median of pair slopes follows the level the series returns to. Past
    FIT_POINTS points, every k-th is used, so a week of samples stays quick."""
    if len(points) > FIT_POINTS:
        k = -(-len(points) // FIT_POINTS)
        points = points[::k]
    slopes = [(v1 - v0) / (t1 - t0)
              for i, (t0, v0) in enumerate(points) for t1, v1 in points[i + 1:] if t1 > t0]
    return statistics.median(slopes) * 3600000.0 if slopes else 0.0


def in_laps(sample):
    """A trend fit, whole-run or rolling, takes only the samples the laps saw:
    none taken before the first lap began (_lap 0) or after the laps= summary
    line (None). The first, taken before the workload, and the last, taken as
    it exited, see its memory and threads come and go at once: a step, which a
    fit of a census a minute would read as a trend, most of all in a short run
    or window. The band still holds every sample."""
    return bool(sample["_lap"])


def windows(points, span_ms, step_ms):
    """Every window of span_ms that spans at least span_ms less GAP_FACTOR steps
    (the cadence slips a little each sample) with MIN_FIT points, starting at a
    point at least a tenth of the span after the last one started (a window a
    sample of a real soak's cadence apart, at a census a minute)."""
    last = None
    for i in range(len(points)):
        if last is not None and points[i][0] - last < span_ms / 10:
            continue
        win = [p for p in points[i:] if p[0] - points[i][0] <= span_ms]
        if win[-1][0] - points[i][0] < span_ms - GAP_FACTOR * step_ms or len(win) < MIN_FIT:
            break
        last = points[i][0]
        yield win


def lap_baselines(samples, series, use_max, warm_ms):
    """[(lap, baseline)] for each lap whose samples all follow the warm-up: the
    lap's minimum, or its maximum."""
    by_lap = {}
    for s in samples:
        if s["_lap"] and series in s:
            by_lap.setdefault(s["_lap"], []).append((s["t_ms"], s[series]))
    out = []
    for lap in sorted(by_lap):
        pts = by_lap[lap]
        if pts[0][0] < warm_ms:
            continue
        vals = [v for _, v in pts]
        out.append((lap, max(vals) if use_max else min(vals)))
    return out


def lap_floor_points(samples, series, warm_ms):
    """[(t_ms, v)] one per lap whose samples all follow the warm-up: the lap's
    lowest value and when it was taken. The level a spiky series returns to."""
    by_lap = {}
    for s in samples:
        if s["_lap"] and series in s:
            by_lap.setdefault(s["_lap"], []).append((s["t_ms"], s[series]))
    return [min(pts, key=lambda p: p[1]) for _, pts in sorted(by_lap.items())
            if pts[0][0] >= warm_ms]


def lap_slope(base):
    """The Theil-Sen slope of [(lap, v)], units a lap."""
    slopes = [(v1 - v0) / (l1 - l0)
              for i, (l0, v0) in enumerate(base) for l1, v1 in base[i + 1:]]
    return statistics.median(slopes) if slopes else 0.0


def check_lapend(lapend, laps, row, problems, report):
    """The lap-end values must be taken after the same suite in every lap that
    ran, each a valid count (a suite line a lap lacks, or a -1 for a key the
    snapshot lacked, would otherwise slip another point of the lap in)."""
    series, limit = row["series"], row["lap"]
    suites = {v.get("_suite") for v in lapend.values()}
    missing = [lap for lap in sorted(laps) if series not in lapend.get(lap, {})]
    bad = [lap for lap, v in lapend.items() if v.get(series, 0) < 0]
    if missing or bad or len(suites) > 1:
        problems.append(f"{series}: lap-end values missing for laps {missing}, invalid for "
                        f"{sorted(bad)}, or taken after different suites {sorted(suites)}")
        return
    base = [(lap, v[series]) for lap, v in sorted(lapend.items()) if lap > 1]
    if len(base) < 3:
        problems.append(f"{series}: {len(base)} lap-end values after the first lap; the "
                        f"per-lap check needs 3")
        return
    growth = lap_slope(base)
    leak = -growth if limit < 0 else growth
    if leak > abs(limit):
        problems.append(f"{series}: the lap-end value moves {growth:+.0f} a lap, over the "
                        f"per-lap limit {limit:+g} ({' '.join(f'{lp}:{v}' for lp, v in base)})")
    report.append(f"{series:32s} lapend   laps={len(base)} {base[0][1]}..{base[-1][1]} "
                  f"slope={growth:+.0f}/{limit:+g} a lap")


def check_series(samples, row, settings, interval_ms, problems, report):
    series, kind, warm_min = row["series"], row["kind"], row["warm"]
    band, trend = row["band"], row["trend"]
    vals = [(s["t_ms"], s.get(series)) for s in samples]
    missing = [s["sample"] for s in samples if series not in s]
    if missing:
        problems.append(f"{series}: missing from {len(missing)} of {len(samples)} samples "
                        f"(first: sample {missing[0]})")
        return
    if kind == "zero":
        bad = [(t, v) for t, v in vals if v != 0]
        if bad:
            problems.append(f"{series}: {bad[0][1]} at t={bad[0][0] / 1000:.0f} s, want 0 "
                            f"({len(bad)} samples)")
        report.append(f"{series:32s} zero     max={max(v for _, v in vals)}")
        return
    if kind == "ceiling":
        top = max(vals, key=lambda p: p[1])
        if top[1] > band:
            problems.append(f"{series}: {top[1]} at t={top[0] / 1000:.0f} s over the "
                            f"ceiling {band:g}")
        report.append(f"{series:32s} ceiling  max={top[1]} ceiling={band:g}")
        return
    if kind in ("counter", "progress"):
        for (_, v0), (t1, v1) in zip(vals, vals[1:]):
            if v1 < v0 or (kind == "progress" and v1 == v0):
                problems.append(f"{series}: {v0} -> {v1} at t={t1 / 1000:.0f} s, a "
                                f"{'reset' if v1 < v0 else 'stall'}")
                break
        report.append(f"{series:32s} {kind:8s} first={vals[0][1]} last={vals[-1][1]}")
        return
    warm_ms = warm_min * 60000
    post = [(t, v) for t, v in vals if t >= warm_ms]
    # The fits, unlike the band, take only the samples the laps saw.
    running = [(t, v) for (t, v), s in zip(vals, samples) if t >= warm_ms and in_laps(s)]
    if (len(running) < MIN_FIT or 2 * len(post) < len(vals) or
            2 * (post[-1][0] - post[0][0]) < vals[-1][0] - vals[0][0]):
        problems.append(f"{series}: {len(post)} of {len(vals)} samples after the "
                        f"{warm_min:g}-minute warm-up, {len(running)} of them in the laps; "
                        f"the fit needs {MIN_FIT} and half the run's samples and time")
        return
    if row["value"] == "first":
        centre, how = post[0][1], "first"
    elif row["value"] is not None:
        centre, how = row["value"], "value"
    else:
        centre, how = statistics.median(v for _, v in post), "median"
    worst = max(post, key=lambda p: abs(p[1] - centre))
    dev = abs(worst[1] - centre)
    if dev > band:
        problems.append(f"{series}: {worst[1]} at t={worst[0] / 1000:.0f} s is {dev:g} from "
                        f"the {how} {centre:g}, over the band {band:g}")
    line = (f"{series:32s} level    n={len(post)} {how}={centre:g} max_dev={dev:g}/{band:g}")
    if trend is not None:
        # A series with a per-lap minimum check is spiky by design (the suite
        # spawns bursts that a late sample can catch): a whole-run fit through
        # every sample then reads where the bursts fell, so it follows the
        # lap floors, the level the series returns to. Other series fit all.
        floors = (lap_floor_points(samples, series, warm_ms)
                  if row["lap"] is not None and row["lap"] >= 0 else [])
        fit = floors if len(floors) >= 3 else running
        slope = slope_per_hour(fit)
        if abs(slope) > trend:
            what = "lap floors" if fit is floors else "samples"
            problems.append(f"{series}: fitted trend {slope:+.1f}/h over {len(fit)} {what}, "
                            f"over the tolerance {trend:g}/h")
        line += f" slope={slope:+.1f}/{trend:g} per h"
    if row["window"] is not None:
        span = settings["window_min"] * 60000
        steep, at, nwin = 0.0, None, 0
        for win in windows(running, span, interval_ms):
            nwin += 1
            s = slope_per_hour(win[::-(-len(win) // WINDOW_POINTS)])
            if abs(s) > abs(steep):
                steep, at = s, win[0][0]
        if not nwin:
            problems.append(f"{series}: no {settings['window_min']}-minute window after the "
                            f"warm-up")
        elif abs(steep) > row["window"]:
            problems.append(f"{series}: {settings['window_min']}-minute window from "
                            f"t={at / 1000:.0f} s trends {steep:+.1f}/h, over the window "
                            f"tolerance {row['window']:g}/h")
        line += f" windows={nwin} steepest={steep:+.1f}/{row['window']:g} per h"
    if row["lap"] is not None:
        limit = row["lap"]
        base = lap_baselines(samples, series, limit < 0, warm_ms)
        if len(base) < 3:
            problems.append(f"{series}: {len(base)} laps after the warm-up; the per-lap "
                            f"baseline needs 3")
        else:
            growth = lap_slope(base)
            leak = -growth if limit < 0 else growth
            if leak > abs(limit):
                problems.append(f"{series}: lap {'maxima' if limit < 0 else 'minima'} move "
                                f"{growth:+.0f} a lap, over the per-lap limit {limit:+g} "
                                f"({' '.join(f'{lp}:{v}' for lp, v in base)})")
            line += f" lap_{'max' if limit < 0 else 'min'}={growth:+.0f}/{limit:+g} a lap"
    report.append(line)


def check_loader(log, samples, per_window, problems, report):
    """Loader-context failures: one marked window in every lap, exactly
    per_window inside each, and none outside (roottask's exact count)."""
    wins, inside, open_at, closed = log["windows"], 0, None, {}
    for n, edge, v, lap in wins:
        if v < 0:
            problems.append(f"loader-share window {edge} at line {n} could not read the count")
            return
        if edge == "begin":
            if open_at is not None:
                problems.append(f"loader-share window opened twice (line {n})")
                return
            open_at = (n, v, lap)
            continue
        if open_at is None:
            problems.append(f"loader-share window closed unopened (line {n})")
            return
        if lap != open_at[2]:
            problems.append(f"loader-share window at lines {open_at[0]}-{n} spans laps "
                            f"{open_at[2]} and {lap}")
            return
        closed[lap] = closed.get(lap, 0) + 1
        d = v - open_at[1]
        if d != per_window:
            problems.append(f"loader-share window at lines {open_at[0]}-{n}: {d} loader-context "
                            f"failures, want exactly {per_window}")
        inside += d
        open_at = None
    if open_at is not None:
        problems.append(f"loader-share window at line {open_at[0]} never closed")
    # Every lap runs the vfs cases once: a lap without its window (the cases
    # skipped, or their marker lines lost) proves nothing about the count.
    wrong = [lap for lap in sorted(set(log["laps"]) | set(closed)) if closed.get(lap) != 1]
    if wrong:
        problems.append(f"loader-share windows per lap: "
                        f"{' '.join(f'{lap}:{closed.get(lap, 0)}' for lap in wrong)}, "
                        f"want one in each lap")
    if LOADER_KEY not in samples[0] or LOADER_KEY not in samples[-1]:
        return  # check_series reports the missing series
    total = samples[-1][LOADER_KEY] - samples[0][LOADER_KEY]
    if total != inside:
        problems.append(f"{total - inside} loader-context failures outside the loader-share "
                        f"windows ({total} in all, {inside} inside {len(wins) // 2})")
    report.append(f"{'loader-context failures':32s} windows={len(wins) // 2} inside={inside} "
                  f"outside={total - inside}")


def max_interval_s(settings):
    """The longest census interval, in whole seconds, at which a rolling window
    still holds MIN_FIT samples: MIN_FIT - 1 intervals fit in its span."""
    return settings["window_min"] * 60 // (MIN_FIT - 1)


def verdict(path, doc):
    rows, settings, errors = load_tolerances(doc)
    for e in errors:
        return fail(e)
    log = parse(path)
    problems, report = [], []
    begin, end, samples = log["begin"], log["end"], log["samples"]
    if not begin:
        return fail("no 'census begin' line")
    if not samples:
        return fail("no census sample")
    interval_ms = begin.get("interval_s", 0) * 1000
    if interval_ms <= 0:
        return fail("the begin line has no interval_s")
    max_s = max_interval_s(settings)
    if interval_ms > max_s * 1000:
        problems.append(f"the census interval {interval_ms // 1000} s is over "
                        f"{max_s} s: a {settings['window_min']}-minute "
                        f"window would hold fewer than {MIN_FIT} samples")
    # The guest counts misses against its own budget; it must be the table's.
    budget = [r["band"] for r in rows
              if r["series"] == "crit.window_ns" and r["kind"] == "ceiling"]
    if not budget or begin.get("budget_ns") != budget[0]:
        problems.append(f"the guest's budget_ns={begin.get('budget_ns')} is not the "
                        f"crit.window_ns ceiling {int(budget[0]) if budget else 'missing'}")
    for i, s in enumerate(samples):
        if s.get("sample") != i:
            problems.append(f"sample {i} is numbered {s.get('sample')}: a sample is missing")
            break
        if "t_ms" not in s:
            problems.append(f"sample {i} has no t_ms")
            return fail("; ".join(problems))
    neg = [(s["sample"], k, v) for s in samples for k, v in s.items()
           if not k.startswith("_") and v < 0]
    if neg:
        problems.append(f"sample {neg[0][0]}: {neg[0][1]}={neg[0][2]}, a negative count (a "
                        f"census read failed; {len(neg)} in all)")
    # Time zero is taken for the first sample (soak.c), before the workload.
    if samples[0]["t_ms"] != 0:
        problems.append(f"the first sample is at t_ms={samples[0]['t_ms']}, not 0: it is "
                        f"missing")
    for a, b in zip(samples, samples[1:]):
        if b["t_ms"] <= a["t_ms"]:
            problems.append(f"sample {b['sample']} at t_ms={b['t_ms']} is not after "
                            f"sample {a['sample']} at {a['t_ms']}")
            break
        if b["t_ms"] - a["t_ms"] > GAP_FACTOR * interval_ms:
            problems.append(f"{(b['t_ms'] - a['t_ms']) / 1000:.0f} s between samples "
                            f"{a['sample']} and {b['sample']}, interval {interval_ms // 1000} s")
    census_ceiling = [r["band"] for r in rows
                      if r["series"] == "census.ns" and r["kind"] == "ceiling"]
    if not end:
        problems.append("no 'census end' line: the soak did not finish")
    else:
        if end.get("samples") != len(samples):
            problems.append(f"the end line counts {end.get('samples')} samples, the log "
                            f"holds {len(samples)}")
        for key in ("workload_status", "critical_status", "unreadable", "prio_failed",
                    "misses"):
            if end.get(key) != 0:
                problems.append(f"end line {key}={end.get(key)}, want 0")
        last, work, stop = samples[-1]["t_ms"], end.get("work_t_ms"), end.get("t_ms")
        # The last sample follows the workload's exit at once; the end line
        # follows it by at most the critical task's stop (one-second polls) and
        # the sample's own cost.
        slack = (census_ceiling[0] / 1e6) if census_ceiling else 0
        if work is None or stop is None or "stop_timeout_s" not in begin:
            problems.append("the begin and end lines lack stop_timeout_s, t_ms or work_t_ms")
        else:
            if not work <= last <= work + slack:
                problems.append(f"the last sample at t_ms={last} is not the one taken as the "
                                f"workload exited at {work}")
            if not last <= stop <= last + (begin["stop_timeout_s"] + 1) * 1000 + slack:
                problems.append(f"the end line at t_ms={stop} is not within the critical "
                                f"task's stop of the last sample at {last}")
    for row in rows:
        if row["kind"] == "lapend":
            check_lapend(log["lapend"], log["laps"], row, problems, report)
        else:
            check_series(samples, row, settings, interval_ms, problems, report)
    check_loader(log, samples, settings["loader_per_window"], problems, report)
    cs, ce, lt = log["crit_start"], log["crit_end"], log["lateness"]
    if not cs:
        problems.append("no critical-task phase=start line")
    if not ce:
        problems.append("no critical-task phase=continuing line")
    elif ce.get("misses") != 0:
        problems.append(f"{ce.get('misses')} deadlines missed")
    elif ce.get("periods", 0) < samples[-1].get("crit.periods", 0):
        problems.append("the critical task's end counts fewer periods than the last sample")
    if not lt:
        problems.append("no 'soak critical: lateness' line")
    laps = log["laps"]
    if not laps:
        problems.append("no lap ran")
    # The bound asked for: every lap, or laps until the time had passed (the
    # workload starts no lap after it, so the last sample is past it).
    if begin.get("laps", 0) > 0 and max(laps, default=0) != begin["laps"]:
        problems.append(f"{max(laps, default=0)} laps ran, {begin['laps']} asked for")
    if begin.get("seconds", 0) > 0 and samples[-1]["t_ms"] < begin["seconds"] * 1000:
        problems.append(f"the soak ended at {samples[-1]['t_ms'] / 1000:.0f} s, "
                        f"{begin['seconds']} s asked for")
    for lap in range(1, max(laps, default=0) + 1):
        if laps.get(lap) != ["BEGIN", "PASS"]:
            problems.append(f"lap {lap}: {' '.join(laps.get(lap, ['missing']))}")
    if log["laps_line"] != (max(laps, default=0), 0) and laps:
        problems.append(f"laps summary {log['laps_line']}, want ({max(laps)}, 0)")
    for what, _ in ALLOC_FAILURES:
        seen = [(n, line) for n, w, line in log["alloc"] if w == what]
        if seen:
            problems.append(f"allocation failure ({what}): {len(seen)} lines; line "
                            f"{seen[0][0]}: {seen[0][1].strip()[:120]}")
    for n, line in log["fatal"]:
        problems.append(f"{line.strip()[:80]} at line {n}")
    for line in report:
        print(f"soak-check: {line}")
    print(f"soak-check: {len(samples)} samples over {samples[-1]['t_ms'] / 60000:.1f} min, "
          f"{max(laps, default=0)} laps, critical periods={ce.get('periods') if ce else '?'} "
          f"misses={ce.get('misses') if ce else '?'}")
    if lt:
        print(f"soak-check: lateness p50<={lt.get('p50_ns')} ns p99<={lt.get('p99_ns')} ns "
              f"p99.9<={lt.get('p999_ns')} ns max={lt.get('max_ns')} ns; longest late run "
              f"{lt.get('late_run_periods')} periods at t={lt.get('late_run_t_ms')} ms "
              f"(the budget is a QEMU functional threshold, not a 1 ms real-time claim)")
    if problems:
        for p in problems:
            print(f"soak-check: FAIL: {p}", file=sys.stderr)
        return 1
    print("soak-check: PASS")
    return 0


def measure(path, doc, window_min, every_s, warmup_min=None):
    rows, _, errors = load_tolerances(doc)
    names = [r["series"] for r in rows if r["kind"] == "level"] if not errors else []
    log = parse(path)
    samples = log["samples"]
    if not samples:
        return fail("no census sample")
    names = names or sorted({k for s in samples for k in s if not k.startswith("_")} -
                            {"sample", "t_ms"})
    last = samples[-1]["t_ms"]
    print(f"soak-check: measure: {len(samples)} samples over {last / 60000:.1f} min; "
          f"windows of {window_min} min resampled every {every_s} s")
    step = every_s * 1000
    for name in dict.fromkeys(names):
        vals = [(s["t_ms"], s[name]) for s in samples if name in s]
        if len(vals) < 2:
            print(f"{name:32s} not sampled")
            continue
        # Settled: from this sample on, the series stays inside the range the
        # second half of the run spans.
        half = [v for t, v in vals if t >= last / 2]
        lo, hi = min(half), max(half)
        settle = 0
        for t, v in vals:
            if not lo <= v <= hi:
                settle = t
        start = settle if warmup_min is None else warmup_min * 60000
        post = [(t, v) for t, v in vals if t >= start]
        fit = [(s["t_ms"], s[name]) for s in samples
               if name in s and s["t_ms"] >= start and in_laps(s)]
        floors = lap_floor_points(samples, name, start)
        med = statistics.median(v for _, v in post)
        dev = max(abs(v - med) for _, v in post)
        slopes, lap_min, lap_max = [], [], []
        # Every offset of the cadence, so a real soak's phase is covered.
        for off in range(0, step, max(1000, step // 60)):
            sub, subs, nxt = [], [], start + off
            for s in samples:
                if s["t_ms"] >= nxt and name in s:
                    if s["t_ms"] >= start and in_laps(s):
                        sub.append((s["t_ms"], s[name]))
                    subs.append(s)
                    nxt += step
            slopes += [abs(slope_per_hour(w)) for w in windows(sub, window_min * 60000, step)]
            for out, use_max in ((lap_min, False), (lap_max, True)):
                base = lap_baselines(subs, name, use_max, start)
                if len(base) >= 3:
                    out.append(lap_slope(base))
        print(f"{name:32s} settled_min={settle / 60000:5.1f} median={med:g} max_dev={dev:g} "
              f"min={min(v for _, v in post)} max={max(v for _, v in post)} "
              f"whole_slope={slope_per_hour(fit):+.1f}/h "
              f"floor_slope={slope_per_hour(floors) if len(floors) >= 3 else float('nan'):+.1f}/h "
              f"max_window_slope={max(slopes, default=float('nan')):.1f}/h "
              f"windows={len(slopes)}")
        print(f"{'':32s} per-lap slope at the cadence: min "
              f"[{min(lap_min, default=float('nan')):+.0f}, "
              f"{max(lap_min, default=float('nan')):+.0f}] max "
              f"[{min(lap_max, default=float('nan')):+.0f}, "
              f"{max(lap_max, default=float('nan')):+.0f}] a lap")
        laps = sorted({s["_lap"] for s in samples if s["_lap"]})
        for what, f in (("minima", min), ("maxima", max)):
            print(f"{'':32s} lap {what} " + " ".join(
                f"{lap}:{f(s[name] for s in samples if s['_lap'] == lap and name in s)}"
                for lap in laps if any(s["_lap"] == lap and name in s for s in samples)))
    keys = sorted({k for v in log["lapend"].values() for k in v if not k.startswith("_")})
    for key in keys:
        vals = [(lap, v[key]) for lap, v in sorted(log["lapend"].items()) if key in v]
        later = [p for p in vals if p[0] > 1]
        steps = [b[1] - a[1] for a, b in zip(later, later[1:])]
        print(f"lap-end {key:24s} " + " ".join(f"{lp}:{v}" for lp, v in vals) +
              f" steps={steps} slope={lap_slope(later) if len(later) > 1 else 0:+.0f} a lap")
    wins = log["windows"]
    deltas = [e[2] - b[2] for b, e in zip(wins[::2], wins[1::2])]
    if LOADER_KEY in samples[-1]:
        print(f"{LOADER_KEY:32s} total={samples[-1][LOADER_KEY] - samples[0][LOADER_KEY]} "
              f"per window={deltas}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("log", nargs="?")
    ap.add_argument("--doc", default=str(DOC))
    ap.add_argument("--max-interval", action="store_true",
                    help="print the longest census interval the doc's windows allow, in s")
    ap.add_argument("--measure", action="store_true")
    ap.add_argument("--window", type=int, default=30)
    ap.add_argument("--every", type=int, default=60)
    ap.add_argument("--warmup", type=float,
                    help="--measure: minutes left out (default: when each series settled)")
    a = ap.parse_args()
    if a.max_interval:
        _, settings, errors = load_tolerances(a.doc)
        for e in errors:
            return fail(e)
        print(max_interval_s(settings))
        return 0
    if a.log is None:
        ap.error("a LOG is needed")
    if a.measure:
        return measure(a.log, a.doc, a.window, a.every, a.warmup)
    return verdict(a.log, a.doc)


if __name__ == "__main__":
    sys.exit(main())
