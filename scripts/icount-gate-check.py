#!/usr/bin/env python3
"""Check the icount-gate guest log against the gated rows of docs/rt-budgets.md.

A gated row is an `rt-budget` block with `unit: count` and a `gate-row:` key
naming a row the guest prints:

    icount-gate: row NAME count N samples 10 identical

The guest has already required ten identical controlled samples. This checks
that the count is the recorded one, and refuses to compare against a baseline
taken under other conditions: the block's `config-hash`, `compiler` and
`clock-shift` must be those of this run, since an instruction count is only
comparable under the same build and configuration.

usage: icount-gate-check.py LOG DOC [--config .config] [--compiler TEXT]
"""
import hashlib
import os
import re
import subprocess
import sys


def blocks(text):
    for m in re.finditer(r"^```rt-budget\n(.*?)^```", text, re.M | re.S):
        data = {}
        for line in m.group(1).splitlines():
            if ":" in line:
                k, v = line.split(":", 1)
                data[k.strip()] = v.strip()
        yield data


def main(argv):
    args = argv[1:]
    config = ".config"
    compiler = None
    pos = []
    while args:
        a = args.pop(0)
        if a == "--config":
            config = args.pop(0)
        elif a == "--compiler":
            compiler = args.pop(0)
        else:
            pos.append(a)
    if len(pos) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    log = open(pos[0], encoding="utf-8", errors="replace").read().replace("\r", "")
    doc = open(pos[1], encoding="utf-8").read()

    if compiler is None:
        cc = os.environ.get("CROSS_COMPILE", "riscv-none-elf-") + "gcc"
        compiler = subprocess.run([cc, "--version"], capture_output=True,
                                  text=True, check=True).stdout.splitlines()[0]
    cfg = "sha256:" + hashlib.sha256(open(config, "rb").read()).hexdigest()
    shift = re.search(r"^icount-gate: calibration clock-shift (\d+)$", log, re.M)
    shift = shift.group(1) if shift else None

    rows = {}
    for m in re.finditer(r"^icount-gate: row (\S+) count (\d+) samples (\d+) "
                         r"identical$", log, re.M):
        if m.group(1) in rows:
            print(f"icount-gate: row {m.group(1)} printed twice", file=sys.stderr)
            return 1
        rows[m.group(1)] = (int(m.group(2)), int(m.group(3)))

    gated = [b for b in blocks(doc) if "gate-row" in b]
    if not gated:
        print(f"{pos[1]}: no gated row (`gate-row:`) to check", file=sys.stderr)
        return 1
    rc = 0
    seen = set()
    for b in gated:
        name = b["gate-row"]
        seen.add(name)
        if b.get("unit") != "count":
            print(f"icount-gate: {name}: a gated row is `unit: count`", file=sys.stderr)
            rc = 1
            continue
        for key, have in (("config-hash", cfg), ("compiler", compiler),
                          ("clock-shift", shift)):
            if b.get(key) != have:
                print(f"icount-gate: {name}: baseline {key} `{b.get(key)}` does "
                      f"not match this run's `{have}`; refusing to compare",
                      file=sys.stderr)
                rc = 1
        if name not in rows:
            print(f"icount-gate: {name}: the guest printed no repeatable row",
                  file=sys.stderr)
            rc = 1
            continue
        count, samples = rows[name]
        missing = [k for k in ("max-count", "budget-count") if k not in b]
        if missing:
            print(f"icount-gate: {name}: missing `{missing[0]}`", file=sys.stderr)
            rc = 1
            continue
        want = int(b["max-count"])
        budget = int(b["budget-count"])
        if samples != 10 or b.get("samples") != "10":
            print(f"icount-gate: {name}: ten identical samples required",
                  file=sys.stderr)
            rc = 1
        if count > budget:
            print(f"icount-gate: {name}: {count} instructions exceeds budget "
                  f"{budget}: extra work on the path", file=sys.stderr)
            rc = 1
        elif count > want:
            print(f"icount-gate: {name}: {count} instructions, baseline {want}: "
                  "extra work on the path", file=sys.stderr)
            rc = 1
        elif count < want:
            print(f"icount-gate: {name}: {count} instructions, baseline {want}: "
                  "update the baseline in the same change", file=sys.stderr)
            rc = 1
        else:
            print(f"  icount-gate {name}: {count} instructions, baseline {want}, "
                  f"budget {budget}")
    for name in sorted(set(rows) - seen):
        print(f"icount-gate: row {name} has no gated block", file=sys.stderr)
        rc = 1
    return rc


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
