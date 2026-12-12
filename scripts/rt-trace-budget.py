#!/usr/bin/env python3
"""Emit rt-budget blocks from rt-trace-sched.py measure_summary rows, teardown-span and pte-span logs."""

import argparse
import csv
import re
import sys
from pathlib import Path


CLASS_NAMES = {
    "fs": "LKL ext4 traced request round trip",
    "fs-rt": "LKL ext4 traced under-load native wake",
    "net": "LKL network traced request round trip",
    "net-rt": "LKL network traced under-load native wake",
    "net-blocked": "LKL network traced blocked-poll timeout",
    "net-revoke": "LKL network traced revoke",
    "pi_boost": "priority-inheritance boost span",
}

BUDGET_NS = {
    "pte_span_wake": 30000000,
    "fs": 2000000,
    "fs-rt": 2000000,
    "net": 2000000,
    "net-rt": 2000000,
}

# teardown-span (tests/userland/rt-latency/teardown-span.c) prints one line per
# round of timed gated-channel revokes at a given process count.
TEARDOWN_ROUND_PREFIX = "teardown-span: procs="
TEARDOWN_RE = re.compile(
    r"^teardown-span: procs=(\d+) round=\d+ samples=(\d+) "
    r"min_ns=(\d+) p50_ns=(\d+) p99_ns=(\d+) max_ns=(\d+)\s*$"
)

# Its verdict line: the boot set's and the full table's lowest round medians,
# their ratio and the limit the probe applied.  The limit is the host's as well
# (RATIO_LIMIT_X1000 in teardown-span.c, docs/rt-budgets.md): a probe that
# loosened its own limit, or misreported its ratio, must not yield evidence.
TEARDOWN_VERDICT_PREFIX = "teardown-span: base_procs="
TEARDOWN_VERDICT_RE = re.compile(
    r"^teardown-span: base_procs=(\d+) base_p50_ns=(\d+) full_procs=(\d+) "
    r"full_p50_ns=(\d+) ratio_x1000=(\d+) limit_x1000=(\d+)\s*$"
)
TEARDOWN_RATIO_LIMIT_X1000 = 1200

# The interrupt-release case of the same probe (interrupt_release_scale) prints
# its own rounds and verdict: the release span of an exiting thread holding one
# attachment, with no extra attachments in the system and with the holder's
# sources * per_source live.  The verdict repeats the probe's own limit
# (IRQ_RATIO_LIMIT_X1000 in teardown-span.c, docs/rt-budgets.md) and its fill,
# so a probe that loosened either yields no evidence.
IRQ_ROUND_PREFIX = "teardown-span: interrupt_release attached="
IRQ_RE = re.compile(
    r"^teardown-span: interrupt_release attached=(\d+) round=\d+ "
    r"samples=(\d+) min_ns=(\d+) p50_ns=(\d+) p99_ns=(\d+) max_ns=(\d+)\s*$"
)
IRQ_VERDICT_PREFIX = "teardown-span: interrupt_release_scale base_attached="
IRQ_VERDICT_RE = re.compile(
    r"^teardown-span: interrupt_release_scale base_attached=(\d+) "
    r"base_p50_ns=(\d+) full_attached=(\d+) full_p50_ns=(\d+) "
    r"sources=(\d+) per_source=(\d+) ratio_x1000=(\d+) limit_x1000=(\d+)\s*$"
)
IRQ_RATIO_LIMIT_X1000 = 2000
IRQ_SOURCES = 8
IRQ_PER_SOURCE = 32

# Fields printed by the scoped pte-span probe. Require the individual rounds
# as well as the verdict so a surplus in one round cannot hide a missing wake
# or short range in another.
PTE_ROUND_FIELDS = (
    "round start map_next unmap_next map_calls map_max_ns unmap_calls "
    "unmap_max_ns reserve_holds reserve_max_ns reserve_max_len longest_len "
    "map_deadlines map_wakes_inside map_wake_max_ns unmap_deadlines unmap_wake_max_ns"
).split()
PTE_SYSTEM_FIELDS = (
    "system_calls longest_len max_op max_len max_ns explicit_prealloc_calls "
    "explicit_prealloc_max_ns"
).split()
PTE_TOTAL_FIELDS = (
    "rounds map_calls map_bytes map_max_ns unmap_calls unmap_max_ns reserve_holds "
    "reserve_max_ns reserve_max_len longest_len limit_len map_deadlines "
    "map_wakes_inside map_wake_max_ns budget_ns"
).split()
PTE_LIMIT_LEN = 2 << 20
PTE_SPAN_LEN = 64 << 20
PTE_CLASSES = {
    "pte_span_map": "pte span, as_slock hold of one MAP call, 64 MiB mmap",
    "pte_span_unmap": "pte span, as_slock hold of one UNMAP call, 64 MiB munmap",
    "pte_span_reserve": "pte span, table reserve count under as_slock",
    "pte_span_prealloc": "pte span, as_slock hold of one PREALLOC call",
    "pte_span_combined_wake": "pte span, 1 ms waker lateness over a 64 MiB mmap, munmap",
    "pte_span_wake": "pte span, 1 ms FIFO waker lateness during 64 MiB mmap",
}

RAW_RE = re.compile(
    r"lkl-measure:\s+mode=([A-Za-z0-9_-]+)\s+samples=(\d+)\s+"
    r"max_ns=(\d+)\s+p99_ns=(\d+)"
)


def measure_rows(path):
    with path.open(newline="", encoding="utf-8", errors="replace") as f:
        for row in csv.reader(f):
            if not row or row[0] != "measure_summary":
                continue
            if row[1] == "mode":
                continue
            if len(row) != 7:
                raise SystemExit(f"{path}: malformed measure_summary row: {row}")
            yield {
                "mode": row[1],
                "count": row[2],
                "p99": row[5],
                "max": row[6],
            }


def lkl_host_rows(path):
    """Yield budget rows from an rt-trace-lkl-host.py CSV.

    That CSV has op,count,min_ns,p50_ns,p99_ns,max_ns per host-op type. Map each
    op to an lkl_host_<op> mode so emit_block gives it a host wait-span class.
    """
    with path.open(newline="", encoding="utf-8", errors="replace") as f:
        for row in csv.reader(f):
            if not row or row[0] == "op" or row[0].startswith("warning"):
                continue
            if len(row) != 6:
                raise SystemExit(f"{path}: malformed lkl-host row: {row}")
            yield {
                "mode": f"lkl_host_{row[0]}",
                "count": row[1],
                "p99": row[4],
                "max": row[5],
            }


def span_evidence(path, what, round_what, key, round_prefix, round_re,
                  verdict_prefix, verdict_re):
    """Parse the last run of one teardown-span probe in a guest log.

    A run is the round lines up to and including its verdict line; rounds
    after the last verdict belong to no verdict and are ignored, as are those
    of earlier runs.  The probe gates on the lowest round median at each of its
    two fills, so the rows are those rounds, and the verdict has to name
    exactly those fills and those medians (its first four fields): a verdict
    the rows do not back, or rows the verdict does not account for, yields no
    evidence.  `what` names the probe, `round_what` its round lines and `key`
    the fill column.  Returns (the verdict's fields, {fill: (samples, p50, p99,
    max)}); SystemExit on any mismatch.
    """
    text = path.read_text(encoding="utf-8", errors="replace").replace("\r", "")
    rounds = []
    verdict = None
    for line in text.split("\n"):
        # serial output can carry a prefix before the probe's text
        at = line.find("teardown-span: ")
        if at < 0:
            continue
        line = line[at:]
        if line.startswith(verdict_prefix):
            match = verdict_re.match(line)
            if not match:
                raise SystemExit(f"rt-trace-budget: {path}: malformed {what} "
                                 f"verdict line: {line}")
            verdict = (tuple(int(g) for g in match.groups()), rounds)
            rounds = []
        elif line.startswith(round_prefix):
            match = round_re.match(line)
            if not match:
                raise SystemExit(f"rt-trace-budget: {path}: malformed "
                                 f"{round_what} line: {line}")
            rounds.append(tuple(int(g) for g in match.groups()))
    if verdict is None:
        raise SystemExit(f"rt-trace-budget: {path}: no {what} verdict line")
    fields, rounds = verdict
    base, base_p50, full, full_p50 = fields[:4]

    best = {}
    for fill, count, low, p50, p99, peak in rounds:
        if count == 0 or not low <= p50 <= p99 <= peak:
            raise SystemExit(f"rt-trace-budget: {path}: inconsistent {round_what} "
                             f"at {key}={fill}: samples={count} min_ns={low} "
                             f"p50_ns={p50} p99_ns={p99} max_ns={peak}")
        if fill not in best or p50 < best[fill][1]:
            best[fill] = (count, p50, p99, peak)
    for name, fill, p50 in (("base", base, base_p50), ("full", full, full_p50)):
        if fill not in best:
            raise SystemExit(f"rt-trace-budget: {path}: {what} verdict "
                             f"{name}_{key}={fill} has no round rows")
        if best[fill][1] != p50:
            raise SystemExit(f"rt-trace-budget: {path}: {what} verdict "
                             f"{name}_p50_ns={p50} is not the lowest round median "
                             f"{best[fill][1]} at {key}={fill}")
    extra = sorted(set(best) - {base, full})
    if extra:
        raise SystemExit(f"rt-trace-budget: {path}: {round_what} rows at {key}="
                         f"{','.join(str(f) for f in extra)} are not in the verdict")
    return fields, best


def teardown_run(path):
    """Parse the last teardown-span run in a guest log and check it.

    Returns {procs: (samples, p50, p99, max)}; SystemExit on any mismatch.
    """
    (base, base_p50, full, full_p50, ratio, limit), best = span_evidence(
        path, "teardown-span", "teardown-span round", "procs", TEARDOWN_ROUND_PREFIX,
        TEARDOWN_RE, TEARDOWN_VERDICT_PREFIX, TEARDOWN_VERDICT_RE)
    if limit != TEARDOWN_RATIO_LIMIT_X1000:
        raise SystemExit(f"rt-trace-budget: {path}: teardown-span applied limit_x1000="
                         f"{limit}, not {TEARDOWN_RATIO_LIMIT_X1000}")
    if full <= base or base_p50 == 0 or ratio != full_p50 * 1000 // base_p50:
        raise SystemExit(f"rt-trace-budget: {path}: teardown-span ratio_x1000={ratio} "
                         f"does not follow from {full_p50} ns at {full} processes over "
                         f"{base_p50} ns at {base}")
    if ratio > TEARDOWN_RATIO_LIMIT_X1000:
        raise SystemExit(f"rt-trace-budget: {path}: teardown-span ratio_x1000={ratio} "
                         f"over the limit {TEARDOWN_RATIO_LIMIT_X1000}")
    return best


def irq_release_run(path):
    """Parse the last interrupt_release_scale run in a guest log and check it,
    as teardown_run does the gated-channel run.

    The verdict also has to report the probe's fill (every source at the
    per-level limit) and limit, and give a ratio the medians back that is
    within the limit.
    Returns {attached: (samples, p50, p99, max)}; SystemExit on any mismatch.
    """
    (base, base_p50, full, full_p50, sources, per_source, ratio,
     limit), best = span_evidence(
        path, "interrupt_release_scale", "interrupt_release round", "attached",
        IRQ_ROUND_PREFIX, IRQ_RE, IRQ_VERDICT_PREFIX, IRQ_VERDICT_RE)
    if (sources, per_source) != (IRQ_SOURCES, IRQ_PER_SOURCE) or \
            base != 0 or full != sources * per_source:
        raise SystemExit(f"rt-trace-budget: {path}: interrupt_release_scale fill "
                         f"base_attached={base} full_attached={full} "
                         f"sources={sources} per_source={per_source}, not "
                         f"0 and {IRQ_SOURCES * IRQ_PER_SOURCE} over "
                         f"{IRQ_SOURCES} x {IRQ_PER_SOURCE}")
    if limit != IRQ_RATIO_LIMIT_X1000:
        raise SystemExit(f"rt-trace-budget: {path}: interrupt_release_scale "
                         f"applied limit_x1000={limit}, not "
                         f"{IRQ_RATIO_LIMIT_X1000}")
    if base_p50 == 0 or ratio != full_p50 * 1000 // base_p50:
        raise SystemExit(f"rt-trace-budget: {path}: interrupt_release_scale "
                         f"ratio_x1000={ratio} does not follow from {full_p50} ns "
                         f"with {full} attachments over {base_p50} ns with {base}")
    if ratio > IRQ_RATIO_LIMIT_X1000:
        raise SystemExit(f"rt-trace-budget: {path}: interrupt_release_scale "
                         f"ratio_x1000={ratio} over the limit "
                         f"{IRQ_RATIO_LIMIT_X1000}")
    return best


def teardown_rows(path):
    """Yield one budget row per fill of the teardown-span log's checked runs:
    mode teardown_span_p<count> per process count of the gated-channel revoke,
    and teardown_irq_a<count> per attachment count of the interrupt release,
    each from its lowest-median round.  Both runs must be present and pass."""
    best = teardown_run(path)
    for procs in sorted(best):
        count, _p50, p99, peak = best[procs]
        yield {
            "mode": f"teardown_span_p{procs}",
            "count": str(count),
            "p99": str(p99),
            "max": str(peak),
        }
    best = irq_release_run(path)
    for attached in sorted(best):
        count, _p50, p99, peak = best[attached]
        yield {
            "mode": f"teardown_irq_a{attached}",
            "count": str(count),
            "p99": str(p99),
            "max": str(peak),
        }


def maxima_rows(sample, classes):
    """Rows of a probe that records maxima only: the p99 column repeats max."""
    for mode, count, peak in classes:
        if sample[count]:
            yield {"mode": mode, "count": str(sample[count]),
                   "p99": str(sample[peak]), "max": str(sample[peak])}


def pte_span_rows(path, require_scoped=False):
    def fail(reason):
        raise SystemExit(f"rt-trace-budget: {path}: pte-span {reason}")

    def fields(line, names):
        pattern = " ".join(name + r"=(\d+)" for name in names)
        match = re.fullmatch(pattern, line)
        if not match:
            fail(f"malformed row: {line!r}")
        return dict(zip(names, map(int, match.groups())))

    # A later invocation owns the verdict even if it stops before its first
    # round. The stage banner also appears when init launches an old probe.
    records = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.rstrip().endswith(("RTMux rt-check: BEGIN", "RTMux rt-check: pte-span")):
            records.clear()
            continue
        _, marker, row = line.partition("pte-span:")
        if marker:
            row = row.strip()
            if (row.startswith(("round=0 ", "phase=map round=0 ")) or
                    (records and records[-1] == "PASS")):
                records.clear()
            records.append(row)
    if len(records) < 2 or records[-1] != "PASS" or not records[-2].startswith("rounds="):
        fail("missing final verdict or PASS")

    summary = records[-2]
    if " prealloc_calls=" in summary:
        if require_scoped:
            fail("combined MAP/UNMAP wake measurement cannot satisfy the scoped MAP gate")
        legacy = fields(summary, ("rounds map_calls map_bytes map_max_ns unmap_calls "
                                  "unmap_max_ns prealloc_calls prealloc_max_ns longest_len "
                                  "limit_len wakes wake_late_max_ns").split())
        if any(not row.startswith("phase=") for row in records[:-2]):
            fail("mixed scoped and legacy PTE records")
        if (legacy["limit_len"] != PTE_LIMIT_LEN or legacy["longest_len"] > PTE_LIMIT_LEN
                or not legacy["rounds"] or not legacy["unmap_calls"] or not legacy["wakes"]
                or legacy["map_bytes"] < legacy["rounds"] * PTE_SPAN_LEN):
            fail("invalid legacy coverage, chunk limit or wake count")
        yield from maxima_rows(legacy, (
            ("pte_span_map", "map_calls", "map_max_ns"),
            ("pte_span_unmap", "unmap_calls", "unmap_max_ns"),
            ("pte_span_prealloc", "prealloc_calls", "prealloc_max_ns"),
            ("pte_span_combined_wake", "wakes", "wake_late_max_ns")))
        return

    if len(records) < 4:
        fail("missing scoped rounds or system-wide sample")
    rounds = [fields(row, PTE_ROUND_FIELDS) for row in records[:-3]]
    system = fields(records[-3], PTE_SYSTEM_FIELDS)
    total = fields(summary, PTE_TOTAL_FIELDS)
    if total["rounds"] != len(rounds):
        fail("inconsistent round count")

    if require_scoped:
        if len(rounds) != 5:
            fail("rt-check-instr requires five complete MAP rounds")
        starts = sorted(r["start"] for r in rounds)
        if any(right < left + PTE_SPAN_LEN for left, right in zip(starts, starts[1:])):
            fail("rt-check-instr MAP ranges overlap")

    if (not 0 < system["longest_len"] <= PTE_LIMIT_LEN
            or system["max_len"] > PTE_LIMIT_LEN
            or system["system_calls"] < total["map_calls"] + total["unmap_calls"]
            or system["longest_len"] < total["longest_len"]):
        fail("missing or inconsistent system-wide sample")

    budget = BUDGET_NS["pte_span_wake"]
    for index, r in enumerate(rounds):
        end = r["start"] + PTE_SPAN_LEN
        if (r["round"] != index or r["map_next"] != end or r["unmap_next"] != end
                or not 0 < r["longest_len"] <= PTE_LIMIT_LEN
                or r["map_calls"] * r["longest_len"] < PTE_SPAN_LEN
                or r["unmap_calls"] * r["longest_len"] < PTE_SPAN_LEN
                or not 0 <= r["map_wakes_inside"] <= r["map_deadlines"]
                or r["map_wake_max_ns"] > budget
                or r["reserve_max_len"] > r["longest_len"]
                or bool(r["reserve_holds"]) != bool(r["reserve_max_len"])
                or (not r["reserve_holds"] and r["reserve_max_ns"])):
            fail(f"invalid coverage, hold or wake in round {index}")

    sums = ("map_calls", "unmap_calls", "reserve_holds", "map_deadlines",
            "map_wakes_inside")
    peaks = ("map_max_ns", "unmap_max_ns", "reserve_max_ns", "reserve_max_len",
             "longest_len", "map_wake_max_ns")
    expected = {k: sum(r[k] for r in rounds) for k in sums}
    expected.update({k: max(r[k] for r in rounds) for k in peaks})
    expected.update(rounds=len(rounds), limit_len=PTE_LIMIT_LEN,
                    map_bytes=len(rounds) * PTE_SPAN_LEN, budget_ns=budget)
    if total != expected or not total["reserve_holds"]:
        fail("inconsistent totals, limits or missing timed table reserve")
    if not total["map_wakes_inside"]:
        fail("no wake fell inside a mapping")

    yield from maxima_rows(total, (
        ("pte_span_map", "map_calls", "map_max_ns"),
        ("pte_span_unmap", "unmap_calls", "unmap_max_ns"),
        ("pte_span_reserve", "reserve_holds", "reserve_max_ns"),
        ("pte_span_wake", "map_deadlines", "map_wake_max_ns")))


def raw_measure_rows(path):
    if path is None:
        return {}
    rows = {}
    text = path.read_text(encoding="utf-8", errors="replace")
    for match in RAW_RE.finditer(text):
        mode = match.group(1)
        rows[mode] = {
            "count": match.group(2),
            "max": match.group(3),
            "p99": match.group(4),
        }
    return rows


def merge_raw(row, raw_rows):
    raw = raw_rows.get(row["mode"])
    if not raw:
        return row
    return {
        "mode": row["mode"],
        "count": raw["count"],
        "p99": raw["p99"],
        "max": raw["max"],
    }


# Platform citation per row class, never per tracelogger mode: a run can mix
# classes (an LKL run also yields kcall rows), and each row must cite what that
# row rests on.  kcall, pi_boost and teardown spans are rdtime deltas and
# nothing else, so their field is fixed here.  fs, net and host each take their own explicit
# option with no fallback to another class, and a mode that maps to no class is
# an error rather than a default.  Interrupt latency is not a measure_summary
# row (it is reported in measure_irq_summary, which this script does not read),
# so there is deliberately no irq class.
TIMER_ONLY = "qemu-only PB-TIMER-RDTIME"
OPTION_FOR = {"fs": "platform_fs", "net": "platform_net",
              "host": "platform_host"}


def row_class(mode):
    """Platform class of one measure row, or None when it is not classified."""
    if (mode == "pi_boost" or mode.startswith("kcall_") or
            mode.startswith("teardown_span_p") or
            mode.startswith("teardown_irq_a") or mode in PTE_CLASSES):
        return "timer"
    if mode.startswith("lkl_host_"):
        return "host"
    if mode in ("fs", "fs-rt"):
        return "fs"
    if mode in ("net", "net-rt", "net-blocked", "net-revoke"):
        return "net"
    return None


def platform_for(args, mode):
    """Platform field for one block, or SystemExit when it cannot be named."""
    cls = row_class(mode)
    if cls is None:
        raise SystemExit(f"rt-trace-budget: row class of mode '{mode}' has no "
                         "platform contract; classify it in row_class()")
    if cls == "timer":
        return TIMER_ONLY
    val = getattr(args, OPTION_FOR[cls])
    if not val:
        raise SystemExit(f"rt-trace-budget: mode '{mode}' is a {cls} row and "
                         f"needs --platform-{cls}")
    return val


def emit_block(args, path, row):
    mode = row["mode"]
    if mode in CLASS_NAMES:
        cls = CLASS_NAMES[mode]
    elif mode in PTE_CLASSES:
        cls = PTE_CLASSES[mode]
    elif mode.startswith("kcall_"):
        # Per-ecall-execution kernel-side cost for one kernel call number; see
        # print_kcalls() in rt-trace-sched.py for the restart-accounting rule.
        cls = f"kcall-{mode[len('kcall_'):]}"
    elif mode.startswith("lkl_host_"):
        cls = f"LKL host {mode[len('lkl_host_'):]} wait span"
    elif mode.startswith("teardown_span_p"):
        # Interrupt-off budget proxy for the teardown phase: one gated-channel
        # cap revoke, a non-preemptible kernel-call span.
        cls = (f"teardown span, gated-channel revoke, "
               f"{mode[len('teardown_span_p'):]} processes")
    elif mode.startswith("teardown_irq_a"):
        # The interrupt release of an exiting thread holding one attachment,
        # with this many more live in the system: a non-preemptible span too.
        cls = (f"teardown span, interrupt release, "
               f"{mode[len('teardown_irq_a'):]} system attachments")
    else:
        cls = f"LKL {mode} traced measurement"
    print("```rt-budget")
    print(f"class: {cls}")
    print(f"command: {args.command}")
    print(f"config-hash: {args.config_hash}")
    print(f"target: {args.target}")
    print(f"platform: {platform_for(args, mode)}")
    print(f"opensbi: {args.opensbi}")
    print(f"kernel-git-sha: {args.kernel_git_sha}")
    if args.date:
        print(f"date: {args.date}")
    print(f"samples: {row['count']}")
    print(f"max-ns: {row['max']}")
    print(f"p99-ns: {row['p99']}")
    if mode in PTE_CLASSES:
        print("p99-method: upper bound from the observed maximum")
    if mode in BUDGET_NS:
        print(f"budget-ns: {BUDGET_NS[mode]}")
    print(f"histogram-artifact: {path}")
    print("```")
    print()


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    ap.add_argument("sched_csv", nargs="*", type=Path)
    ap.add_argument("--command", required=True)
    ap.add_argument("--config-hash", required=True)
    ap.add_argument("--target", required=True)
    for cls in OPTION_FOR:
        ap.add_argument(f"--platform-{cls}", default=None,
                        help=f"platform field for {cls} rows: <class> PB-ID"
                        "[, PB-ID...] from docs/platform-boundary-contracts.md; "
                        "no default and no fallback to another row class")
    ap.add_argument("--opensbi", required=True)
    ap.add_argument("--kernel-git-sha", required=True)
    ap.add_argument("--date", help="optional YYYY-MM-DD; omitted from the block when unset")
    ap.add_argument("--guest-log", type=Path,
                    help="guest serial log with raw lkl-measure rows")
    ap.add_argument("--lkl-host", type=Path,
                    help="rt-trace-lkl-host.py CSV for host-op wait-span blocks")
    ap.add_argument("--teardown-log", type=Path,
                    help="guest serial log with teardown-span round lines and both verdicts")
    ap.add_argument("--pte-span-log", type=Path,
                    help="guest serial log with a pte-span verdict line")
    ap.add_argument("--require-scoped-pte", action="store_true",
                    help="enforce the five distinct scoped MAP ranges of rt-check-instr")
    ap.add_argument("--allow-empty", action="store_true",
                    help="a run with nothing to measure is not an error")
    args = ap.parse_args(argv)
    if args.require_scoped_pte and args.pte_span_log is None:
        ap.error("--require-scoped-pte needs --pte-span-log")
    if (not args.sched_csv and args.teardown_log is None and
            args.pte_span_log is None):
        ap.error("give a sched CSV, --teardown-log or --pte-span-log")
    with open(Path(__file__).with_name("platform-field.ere")) as f:
        field_re = re.compile(f.read().strip())
    for cls, dest in OPTION_FOR.items():
        opt, val = f"--platform-{cls}", getattr(args, dest)
        if val is None:
            continue
        if not field_re.fullmatch(val):
            ap.error(f"{opt} must be `<class> PB-ID[, PB-ID...]`")
        if val.startswith("production "):
            ap.error(f"{opt}: generated blocks come from a harness run and "
                     "cannot claim `production`; edit the block by hand with "
                     "hardware evidence")

    raw_rows = raw_measure_rows(args.guest_log)
    rows = []
    for path in args.sched_csv:
        for row in measure_rows(path):
            rows.append((path, merge_raw(row, raw_rows)))
    if args.lkl_host is not None:
        for row in lkl_host_rows(args.lkl_host):
            rows.append((args.lkl_host, row))
    if args.teardown_log is not None:
        for row in teardown_rows(args.teardown_log):
            rows.append((args.teardown_log, row))
    if args.pte_span_log is not None:
        for row in pte_span_rows(args.pte_span_log, args.require_scoped_pte):
            rows.append((args.pte_span_log, row))
    # name every platform field before printing anything, so an unclassified
    # row leaves no half-written output behind
    for _path, row in rows:
        platform_for(args, row["mode"])
    for path, row in rows:
        emit_block(args, path, row)
    emitted = len(rows)
    if emitted == 0:
        print("rt-trace-budget: no measure_summary rows found", file=sys.stderr)
        return 0 if args.allow_empty else 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
