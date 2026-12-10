#!/usr/bin/env python3
"""Check that scripts/icount-gate-check.py fails what it must fail.

Builds guest logs from the baselines in docs/rt-budgets.md and runs the checker
on them: the exact counts must pass, and each deliberate fault must fail with
its own message (extra work, a stale baseline, a missing row, an unknown row, a
clock shift, compiler or configuration that is not the baseline's, a baseline
whose sample count, unit or budget is missing or wrong, fewer than ten samples).
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
DOC = os.path.join(HERE, "..", "docs", "rt-budgets.md")
CHECK = os.path.join(HERE, "icount-gate-check.py")


def baselines():
    text = open(DOC, encoding="utf-8").read()
    out = {}
    cc = None
    for m in re.finditer(r"^```rt-budget\n(.*?)^```", text, re.M | re.S):
        d = dict(ln.split(": ", 1) for ln in m.group(1).splitlines() if ": " in ln)
        if "gate-row" in d:
            out[d["gate-row"]] = int(d["max-count"])
            cc = d["compiler"]
    return out, cc


def log(rows, shift=1, samples=10):
    lines = [f"icount-gate: calibration clock-shift {shift}"]
    for name, n in rows.items():
        lines.append(f"icount-gate: row {name} count {n} samples {samples} identical")
    return "\n".join(lines) + "\n"


def temp(text, suffix):
    with tempfile.NamedTemporaryFile("w", suffix=suffix, delete=False) as f:
        f.write(text)
    return f.name


def mutated_doc(old, new):
    """The document with the first `old` inside a gated block replaced."""
    text = open(DOC, encoding="utf-8").read()
    start = text.index("gate-row:")
    return text[:start] + text[start:].replace(old, new, 1)


def run(text, compiler, want_rc, want_msg, label, doc=None, config=None):
    """Run the checker on a log; doc and config are text for temporary files."""
    tmp = [temp(text, ".log")]
    args = [tmp[0], DOC if doc is None else temp(doc, ".md")]
    if doc is not None:
        tmp.append(args[1])
    if config is not None:
        tmp.append(temp(config, ".config"))
        args += ["--config", tmp[-1]]
    try:
        p = subprocess.run([sys.executable, CHECK, *args, "--compiler", compiler],
                           capture_output=True, text=True)
    finally:
        for f in tmp:
            os.unlink(f)
    ok = (p.returncode == 0) == (want_rc == 0) and want_msg in p.stdout + p.stderr
    print(f"  {'ok  ' if ok else 'FAIL'} {label}")
    if not ok:
        print(p.stdout + p.stderr, file=sys.stderr)
    return ok


def main():
    base, cc = baselines()
    first = next(iter(base))
    good = dict(base)
    cases = [
        (log(good), cc, 0, "baseline", "exact counts pass"),
        (log({**good, first: good[first] + 1}), cc, 1, "extra work",
         "one more instruction fails"),
        (log({**good, first: good[first] - 1}), cc, 1, "update the baseline",
         "one fewer instruction fails"),
        (log({k: v for k, v in good.items() if k != first}), cc, 1,
         "printed no repeatable row", "a missing row fails"),
        (log({**good, "invented-row": 1}), cc, 1, "has no gated block",
         "a row without a block fails"),
        (log(good, shift=3), cc, 1, "clock-shift", "another clock shift is refused"),
        (log(good), "some other compiler 1.0", 1, "compiler",
         "another compiler is refused"),
        (log(good, samples=9), cc, 1, "ten identical samples",
         "fewer than ten samples fails"),
    ]
    ok = all([run(*c[:3], c[3], c[4]) for c in cases])
    # Faults in the baseline, or in the build it is compared with.
    for old, new, msg, label in (
            ("samples: 10", "samples: 9", "ten identical samples",
             "a baseline taken with fewer samples fails"),
            ("unit: count", "unit: ns", "`unit: count`", "a baseline in another unit fails"),
            ("budget-count:", "budget:", "missing `budget-count`",
             "a baseline without a budget fails")):
        ok = run(log(good), cc, 1, msg, label, doc=mutated_doc(old, new)) and ok
    ok = run(log(good), cc, 1, "config-hash", "another configuration is refused",
             config="CONFIG_OTHER=y\n") and ok
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
