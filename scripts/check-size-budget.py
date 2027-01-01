#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fail when the kernel, roottask, libc.so or the boot image grew past the
recorded baseline.

The baseline is docs/size-baseline.txt: per binary, a growth limit in percent
and the text, data and bss sizes `size` reports.  Each section is compared on
its own, so a gain in text cannot hide behind a loss in bss.  The row of
initramfs.cpio holds the size of the file instead.  Growth of more than the
limit fails. So does a shrink of more than the limit, which asks for the
baseline to be lowered so a later regression is measured from the new floor; a
smaller shrink passes with that note.

The baseline also names the sha256 of the `.config` it was taken from, as a
`config sha256:HEX` line; a build of any other configuration is refused rather
than compared, as the instruction-count gate does.

usage: check-size-budget.py --size TOOL --kernel ELF --roottask ELF
                            --libc SO --initramfs CPIO [--baseline FILE]
                            [--config FILE]
       check-size-budget.py --self-test
"""
import contextlib
import hashlib
import io
import math
import os
import subprocess
import sys
import tempfile

SECTIONS = ("text", "data", "bss")
IMAGE = "initramfs.cpio"


def load_baseline(path):
    base = {}
    base_cfg = None
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.split("#", 1)[0].split()
            if not line:
                continue
            if line[0] == "config" and len(line) == 2:
                base_cfg = line[1]
                continue
            cols = ("bytes",) if line[0] == IMAGE else SECTIONS
            want = " ".join(("name pct", *cols))
            if len(line) != 2 + len(cols):
                raise SystemExit(f"{path}:{n}: want {want}")
            if line[0] in base:
                raise SystemExit(f"{path}:{n}: duplicate row {line[0]}")
            try:
                pct = float(line[1])
                sizes = [int(v) for v in line[2:]]
            except ValueError:
                raise SystemExit(f"{path}:{n}: want {want} as numbers")
            if not math.isfinite(pct) or pct < 0 or min(sizes) < 0:
                raise SystemExit(f"{path}:{n}: bad percentage or size")
            base[line[0]] = (pct, dict(zip(cols, sizes)))
    return base, base_cfg


def measure(size_tool, path):
    try:
        out = subprocess.run([size_tool, path], capture_output=True, text=True,
                             check=True).stdout.splitlines()
        if len(out) != 2:
            raise ValueError("want one header and one row")
        row = out[1].split()
        if len(row) < 3:
            raise ValueError("short row")
        return dict(zip(SECTIONS, map(int, row[:3])))
    except (OSError, subprocess.CalledProcessError, ValueError) as e:
        raise SystemExit(f"size-budget: cannot read the sizes of {path}: {e}")


def image_size(path):
    try:
        return {"bytes": os.path.getsize(path)}
    except OSError as e:
        raise SystemExit(f"size-budget: cannot read the size of {path}: {e}")


def compare(name, limit, base, got):
    rc = 0
    for sec, want in base.items():
        have = got[sec]
        grew = have - want
        allowed = want * limit / 100.0
        if grew > allowed:
            print(f"size-budget: {name} {sec}: {have} bytes, baseline {want}, "
                  f"+{grew} (+{100.0 * grew / max(want, 1):.2f}%) exceeds {limit:g}%: "
                  "extra footprint", file=sys.stderr)
            rc = 1
        elif -grew > allowed:
            print(f"size-budget: {name} {sec}: {have} bytes, baseline {want}, "
                  f"{grew} is past -{limit:g}%: lower the baseline in the same change",
                  file=sys.stderr)
            rc = 1
        else:
            note = "; lower the baseline in the same change" if grew < 0 else ""
            print(f"  size-budget {name} {sec}: {have} bytes, baseline {want}, "
                  f"limit +{int(allowed)}{note}")
    return rc


def self_test():
    base = {"text": 1000, "data": 100, "bss": 0}

    def quiet(got, base=base):
        # the cases below report as a real run does; keep that out of the log
        with contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            return compare("t", 2, base, got)

    ok = quiet({"text": 1020, "data": 100, "bss": 0})
    bad = quiet({"text": 1021, "data": 100, "bss": 0})
    bss = quiet({"text": 1000, "data": 100, "bss": 1})
    for text in ("k nan 1 1 1\n", "k -1 1 1 1\n", "k 2 1 1 1\nk 2 1 1 1\n",
                 "k 2 x 1 1\n", "k 2 1 1 -1\n", "k 2 1\n",
                 f"{IMAGE} 2 1 1 1\n", f"{IMAGE} 2 x\n"):
        with tempfile.NamedTemporaryFile("w", suffix=".txt") as f:
            f.write(text)
            f.flush()
            try:
                load_baseline(f.name)
            except SystemExit:
                continue
        print("size-budget: self-test accepted a bad baseline", file=sys.stderr)
        return 1
    low = quiet({"text": 979, "data": 100, "bss": 0})
    near = quiet({"text": 981, "data": 100, "bss": 0})
    with tempfile.NamedTemporaryFile("w", suffix=".txt") as f:
        f.write(f"{IMAGE} 2 1000\n")
        f.flush()
        image = load_baseline(f.name)[0][IMAGE][1]
    with tempfile.NamedTemporaryFile("wb") as f:
        f.write(bytes(1020))
        f.flush()
        fits = quiet(image_size(f.name), image)
        f.write(b"x")
        f.flush()
        over = quiet(image_size(f.name), image)
    if (ok, bad, bss, low, near, fits, over) != (0, 1, 1, 1, 0, 0, 1):
        print("size-budget: self-test failed", file=sys.stderr)
        return 1
    print("size-budget: self-test ok")
    return 0


def main(argv):
    if argv[1:] == ["--self-test"]:
        return self_test()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    opts = {"--baseline": os.path.join(root, "docs", "size-baseline.txt"),
            "--config": os.path.join(root, ".config")}
    args = argv[1:]
    while args:
        k = args.pop(0)
        if k not in ("--size", "--kernel", "--roottask", "--libc", "--initramfs",
                     "--baseline", "--config") or not args:
            print(__doc__, file=sys.stderr)
            return 2
        opts[k] = args.pop(0)
    for k in ("--size", "--kernel", "--roottask", "--libc", "--initramfs"):
        if k not in opts:
            print(__doc__, file=sys.stderr)
            return 2
    base, base_cfg = load_baseline(opts["--baseline"])
    with open(opts["--config"], "rb") as f:
        cfg = "sha256:" + hashlib.sha256(f.read()).hexdigest()
    if base_cfg is None:
        print(f"size-budget: {opts['--baseline']} has no `config sha256:HEX` line",
              file=sys.stderr)
        return 1
    if base_cfg != cfg:
        print(f"size-budget: the baseline is for configuration {base_cfg}, this "
              f"build is {cfg}; re-baseline for it or build the defconfig",
              file=sys.stderr)
        return 1
    paths = {"kernel": opts["--kernel"], "roottask": opts["--roottask"],
             "libc.so": opts["--libc"], IMAGE: opts["--initramfs"]}
    rc = 0
    for name in sorted(set(base) - set(paths)):
        print(f"size-budget: baseline row {name} names nothing measured", file=sys.stderr)
        rc = 1
    for name, path in paths.items():
        if name not in base:
            print(f"size-budget: {name} has no baseline row", file=sys.stderr)
            rc = 1
            continue
        limit, sizes = base[name]
        got = image_size(path) if name == IMAGE else measure(opts["--size"], path)
        rc |= compare(name, limit, sizes, got)
    return rc


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
