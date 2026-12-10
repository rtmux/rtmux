#!/usr/bin/env python3
import io
import os
import re
import sys
from pathlib import Path


REQUIRED = [
    "class",
    "command",
    "config-hash",
    "target",
    "platform",
    "opensbi",
    "kernel-git-sha",
    "samples",
    "max-ns",
    "p99-ns",
    "histogram-artifact",
]

# `platform: <qemu-only|fixture|production> PB-ID[, PB-ID...]`; the ids are
# resolved by scripts/check-platform-boundary-contracts.sh.
# The pattern is shared through scripts/platform-field.ere.
with open(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                       "platform-field.ere")) as _f:
    PLATFORM_RE = re.compile(_f.read().strip())

# A block with `unit: count` measures how many times something happens, not how
# long it takes: it carries max-count, p99-count and budget-count in place of the
# -ns fields.
COUNT_KEYS = {"max-ns": "max-count", "p99-ns": "p99-count",
              "budget-ns": "budget-count"}
# Each -ns field and its -count counterpart, both ways.
COUNTERPART = {**COUNT_KEYS, **{v: k for k, v in COUNT_KEYS.items()}}


def unit_names(unit):
    """{-ns field: the name a block of this unit gives it}."""
    return COUNT_KEYS if unit == "count" else {k: k for k in COUNT_KEYS}

# An `rt-conditions` block states the conditions a published worst-case figure
# was taken under, for the `rt-budget` block of the same class. It carries the
# worst case itself: a p99 alone does not publish a worst case.
COND_REQUIRED = [
    "class",
    "board",
    "harts",
    "load",
    "duration",
    "method",
    "instrumentation",
    "max-ns",
]

PERF_REQUIRED = [
    "claim",
    "metric",
    "command",
    "config",
    "baseline",
    "result",
    "rollback-threshold",
]

PERF_CLAIM_RE = re.compile(
    r"\b("
    r"lowers? latency|higher throughput|smaller footprint|better scalability|"
    r"faster fast path|reduces? footprint|improves? throughput|scalability win"
    r")\b",
    re.I,
)
PERF_CLAIM_CONTEXT_LINES = 12


def parse_block(text, start_line):
    data = {}
    for off, line in enumerate(text.splitlines(), start_line):
        if not line.strip():
            continue
        if ":" not in line:
            raise ValueError(f"line {off}: expected key: value")
        key, value = line.split(":", 1)
        data[key.strip()] = value.strip()
    return data


def check_gate_labels(path, text, classes):
    """Every row of the `| Class |` summary table says whether it gates.

    The last cell is `gated: <class>`, naming an rt-budget block with a
    `gate-row` (a count the instruction-count gate compares exactly), or
    `observation-only: <why>`. A row with neither is a number nobody has decided
    whether to enforce. Returns 1 on any error. A file without that table is
    not checked.
    """
    rc = 0
    lines = text.splitlines()
    head = next((i for i, ln in enumerate(lines)
                 if re.match(r"\|\s*Class\s*\|", ln)), None)
    if head is None:
        return 0
    cols = [c.strip() for c in lines[head].strip().strip("|").split("|")]
    if cols[-1] != "Gate":
        print(f"{path}: line {head + 1}: the summary table needs a final `Gate` "
              "column", file=sys.stderr)
        return 1
    for i in range(head + 2, len(lines)):
        if not lines[i].lstrip().startswith("|"):
            break
        cells = [c.strip() for c in lines[i].strip().strip("|").split("|")]
        name = cells[0]
        label = cells[-1] if len(cells) == len(cols) else ""
        if label.startswith("observation-only:") and label[17:].strip():
            continue
        m = re.fullmatch(r"gated: (.+)", label)
        if not m:
            print(f"{path}: line {i + 1}: row `{name}` has neither a `gated:` nor "
                  "an `observation-only:` label", file=sys.stderr)
            rc = 1
        elif (not classes.get(m.group(1), {}).get("gate-row") or
              classes[m.group(1)].get("unit") != "count"):
            print(f"{path}: line {i + 1}: row `{name}` is gated on `{m.group(1)}`, "
                  "which is no rt-budget block with a `gate-row` and `unit: count`",
                  file=sys.stderr)
            rc = 1
    return rc


def main(argv):
    schema_only = False
    expect_fail = False
    expect_text = None
    args = argv[1:]
    if args and args[0] == "--expect-fail":
        expect_fail = True
        args = args[1:]
        # the failure must be the named one, so a fixture cannot pass for an
        # unrelated reason
        if args and args[0] == "--expect-error":
            expect_text = args[1]
            args = args[2:]
    if args and args[0] == "--schema-only":
        schema_only = True
        args = args[1:]
    if len(args) != 1:
        print("usage: rt-budgets-check.py [--schema-only] docs/rt-budgets.md",
              file=sys.stderr)
        return 2
    path = Path(args[0])
    # read before capturing stderr so an unreadable file reports its error
    text = path.read_text(encoding="utf-8")
    real_stderr = sys.stderr
    if expect_text is not None:
        sys.stderr = io.StringIO()
    rc = 0
    blocks = list(re.finditer(r"^```rt-budget\n(.*?)^```", text, re.M | re.S))
    for block in blocks:
        start_line = text[:block.start(1)].count("\n") + 1
        try:
            data = parse_block(block.group(1), start_line)
        except ValueError as exc:
            print(f"{path}: {exc}", file=sys.stderr)
            rc = 1
            continue
        unit = data.get("unit")
        if unit not in (None, "count"):
            print(f"{path}: line {start_line}: `unit` must be `count` if present",
                  file=sys.stderr)
            rc = 1
        names = unit_names(unit)
        # both ways: a count block takes no -ns field, an ns block no -count one
        for key in sorted(set(COUNTERPART) - set(names.values())):
            if key in data:
                kind = ("a `unit: count` block" if unit == "count"
                        else "a block without `unit: count`")
                print(f"{path}: line {start_line}: {kind} takes "
                      f"`{COUNTERPART[key]}`, not `{key}`", file=sys.stderr)
                rc = 1
        for key in REQUIRED:
            key = names.get(key, key)
            if key not in data or not data[key]:
                print(f"{path}: line {start_line}: missing `{key}`", file=sys.stderr)
                rc = 1
        if data.get("platform") and not PLATFORM_RE.fullmatch(data["platform"]):
            print(f"{path}: line {start_line}: malformed `platform` "
                  "(want `<class> PB-ID[, PB-ID...]`)", file=sys.stderr)
            rc = 1
        platform_ids = re.findall(r"PB-[A-Z0-9-]+", data.get("platform", ""))
        iommu = [i for i in platform_ids if i.startswith("PB-IOMMU-")]
        # Row-class mapping: only LKL network rows rest on an IOMMU contract, and
        # each cites exactly one of the described/undescribed stream contracts.
        is_net = data.get("class", "").startswith("LKL network")
        if iommu and not is_net:
            print(f"{path}: line {start_line}: only an `LKL network` class may "
                  f"cite {iommu[0]}", file=sys.stderr)
            rc = 1
        if is_net and sorted(set(iommu)) not in (["PB-IOMMU-ABSENT"],
                                                  ["PB-IOMMU-UNDESCRIBED"]):
            print(f"{path}: line {start_line}: an `LKL network` class must cite "
                  "exactly one of PB-IOMMU-ABSENT, PB-IOMMU-UNDESCRIBED",
                  file=sys.stderr)
            rc = 1
        if "date" in data and not re.match(r"^\d{4}-\d{2}-\d{2}$", data["date"]):
            print(f"{path}: line {start_line}: date must be YYYY-MM-DD",
                  file=sys.stderr)
            rc = 1
        budget_key = names["budget-ns"]
        for key in ("samples", names["max-ns"], names["p99-ns"]):
            if key in data and not re.match(r"^\d+$", data[key]):
                print(f"{path}: line {start_line}: `{key}` must be integer",
                      file=sys.stderr)
                rc = 1
        if budget_key in data:
            if not re.match(r"^\d+$", data[budget_key]):
                print(f"{path}: line {start_line}: `{budget_key}` must be integer",
                      file=sys.stderr)
                rc = 1
            elif not schema_only:
                budget = int(data[budget_key])
                for key in (names["max-ns"], names["p99-ns"]):
                    if key in data and re.match(r"^\d+$", data[key]):
                        value = int(data[key])
                        if value > budget:
                            print(
                                f"{path}: line {start_line}: `{key}` {value} "
                                f"exceeds {budget_key} {budget}",
                                file=sys.stderr)
                            rc = 1
    if not blocks:
        print(f"{path}: no rt-budget blocks yet; schema only", file=sys.stderr)
    classes = {}
    for block in blocks:
        try:
            measured = parse_block(block.group(1), 0)
        except ValueError:
            continue
        cls = measured.get("class")
        # an rt-conditions block names its figure by class, so two blocks of
        # one class would leave it matched against whichever came last
        if cls and cls in classes:
            start_line = text[:block.start(1)].count("\n") + 1
            print(f"{path}: line {start_line}: duplicate rt-budget class `{cls}`",
                  file=sys.stderr)
            rc = 1
            continue
        classes[cls] = measured
    rc |= check_gate_labels(path, text, classes)
    for block in re.finditer(r"^```rt-conditions\n(.*?)^```", text, re.M | re.S):
        start_line = text[:block.start(1)].count("\n") + 1
        try:
            data = parse_block(block.group(1), start_line)
        except ValueError as exc:
            print(f"{path}: {exc}", file=sys.stderr)
            rc = 1
            continue
        measured = classes.get(data.get("class"), {})
        # the worst case is in the matched block's unit: a condition on a
        # `unit: count` block carries max-count, not max-ns
        cnames = unit_names(measured.get("unit"))
        for key in COND_REQUIRED:
            key = cnames.get(key, key)
            if key not in data or not data[key]:
                print(f"{path}: line {start_line}: missing `{key}`", file=sys.stderr)
                rc = 1
        if data.get("class") and data["class"] not in classes:
            print(f"{path}: line {start_line}: conditions for `{data['class']}`, "
                  "which no rt-budget block measures", file=sys.stderr)
            rc = 1
        for other in sorted(set(COUNTERPART) - set(cnames.values())):
            if other in data:
                print(f"{path}: line {start_line}: `{other}` does not match the "
                      f"rt-budget block's unit; it takes `{COUNTERPART[other]}`",
                      file=sys.stderr)
                rc = 1
        for key in cnames.values():
            if key not in data or not measured:
                continue
            if key not in measured:
                print(f"{path}: line {start_line}: `{key}` {data[key]}, which the "
                      "rt-budget block does not carry", file=sys.stderr)
                rc = 1
            elif data[key] != measured[key]:
                print(f"{path}: line {start_line}: `{key}` {data[key]} disagrees with "
                      f"the rt-budget block's {measured[key]}", file=sys.stderr)
                rc = 1
        if data.get("harts") and not re.fullmatch(r"[1-9]\d*", data["harts"]):
            print(f"{path}: line {start_line}: `harts` must be a positive integer",
                  file=sys.stderr)
            rc = 1
        if data.get("duration") and not re.match(r"^[1-9]\d* \S", data["duration"]):
            print(f"{path}: line {start_line}: `duration` must start with a count "
                  "(`10000 periods of ...`)", file=sys.stderr)
            rc = 1
        for key in cnames.values():
            if data.get(key) and not re.fullmatch(r"\d+", data[key]):
                print(f"{path}: line {start_line}: `{key}` must be integer", file=sys.stderr)
                rc = 1
        cmax, cbudget = cnames["max-ns"], cnames["budget-ns"]
        if (not schema_only and re.fullmatch(r"\d+", data.get(cbudget, "")) and
                re.fullmatch(r"\d+", data.get(cmax, "")) and
                int(data[cmax]) > int(data[cbudget])):
            print(f"{path}: line {start_line}: `{cmax}` {data[cmax]} exceeds "
                  f"{cbudget} {data[cbudget]}", file=sys.stderr)
            rc = 1
    perf_blocks = list(re.finditer(r"^```perf-evidence\n(.*?)^```",
                                   text, re.M | re.S))
    perf_ranges = []
    masked = text
    for block in perf_blocks:
        start = text[:block.start()].count("\n") + 1
        end = text[:block.end()].count("\n") + 1
        perf_ranges.append((start, end))
        masked = masked[:block.start()] + (" " * (block.end() - block.start())) + \
            masked[block.end():]
    for claim in PERF_CLAIM_RE.finditer(masked):
        line = text[:claim.start()].count("\n") + 1
        line_text = text.splitlines()[line - 1]

        if "Performance-oriented patches that claim" in line_text:
            continue
        if "must add a before/after evidence block" in line_text:
            continue
        if not any(abs(line - start) <= PERF_CLAIM_CONTEXT_LINES or
                   start <= line <= end
                   for start, end in perf_ranges):
            print(f"{path}: line {line}: performance claim needs nearby "
                  "`perf-evidence`", file=sys.stderr)
            rc = 1
    for block in perf_blocks:
        start_line = text[:block.start(1)].count("\n") + 1
        try:
            data = parse_block(block.group(1), start_line)
        except ValueError as exc:
            print(f"{path}: {exc}", file=sys.stderr)
            rc = 1
            continue
        for key in PERF_REQUIRED:
            if key not in data or not data[key]:
                print(f"{path}: line {start_line}: missing `{key}`", file=sys.stderr)
                rc = 1
        for key in ("baseline", "result"):
            if key in data and data[key] and not re.search(r"\d", data[key]):
                print(f"{path}: line {start_line}: `{key}` must name measured data",
                      file=sys.stderr)
                rc = 1
    if expect_text is not None:
        errs = sys.stderr.getvalue().splitlines()
        sys.stderr = real_stderr
        # schema-only notes are not errors
        errs = [e for e in errs if "schema only" not in e]
        if rc != 0 and (not errs or any(expect_text not in e for e in errs)):
            print(f"{path}: failed, but not only with '{expect_text}':",
                  file=sys.stderr)
            print("\n".join(errs), file=sys.stderr)
            return 1
    if expect_fail:
        if rc != 0:
            return 0
        print(f"{path}: negative fixture unexpectedly passed", file=sys.stderr)
        return 1
    return rc


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
