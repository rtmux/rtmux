#!/usr/bin/env python3
#
# /sys/kstats keys are written twice: in the format strings of synth_kstats()
# (servers/roottask/path/sysfs.c), which prints them, and in the "Keys" table of
# docs/kstats.md, which says what each means and which soak-check.py and the
# leak tests rely on. Gate that the two name the same keys: every key the file
# can print is documented, and every documented key is printed.
#
# A key whose name is built at run time is matched by its template: the
# printed "soul.%s.used" is the documented "soul.<name>.used", "timer.%u.intr"
# is "timer.<hart>.intr".
#
# Also gate the snapshot bound: the gauges other than the soul pools, the
# per-hart lines and the instrumented ones, each at its conversion's widest (20
# digits for a 64-bit value, 10 for a 32-bit one, 11 for a signed one), must fit
# SYSFS_KSTATS_GAUGES, or the last of them are dropped for kstats.truncated=1.
#
# SPDX-License-Identifier: Apache-2.0

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "servers/roottask/path/sysfs.c"
DOC = ROOT / "docs/kstats.md"

# Keys printed on an error path only, which the doc describes in prose.
PROSE_ONLY = {"soul.error"}


def printed_keys():
    """Every key=value key in synth_kstats(), with %-conversions in a key's
    name turned into a placeholder, or None if the function is missing."""
    text = SOURCE.read_text()
    func = re.search(r"^static size_t synth_kstats\(.*?^\}", text, re.S | re.M)
    if not func:
        return None
    body = re.sub(r"/\*.*?\*/", "", func.group(0), flags=re.S)
    # Adjacent literals form one string, so join every literal of the body.
    literals = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', body))
    # The truncation marker is a macro, printed whole.
    macro = re.search(r'#define SYSFS_KSTATS_TRUNCATED "([^"]*)"', text)
    if macro:
        literals += macro.group(1)
    keys = set()
    for line in literals.split("\\n"):
        m = re.fullmatch(r"([a-z_][\w.%]*)=\S+", line)
        if m:
            keys.add(re.sub(r"%[a-z]+", "<>", m.group(1)))
    return keys


# Widest text of each conversion a gauge prints.
WIDTH = {"llu": 20, "lld": 20, "lu": 20, "ld": 20, "zu": 20, "u": 10, "x": 10,
         "d": 11}


def gauge_bound():
    """(widest gauge bytes, SYSFS_KSTATS_GAUGES, problems): the gauges that
    share SYSFS_KSTATS_GAUGES, each line at its widest."""
    text = SOURCE.read_text()
    func = re.search(r"^static size_t synth_kstats\(.*?^\}", text, re.S | re.M)
    bound = re.search(r"^#define SYSFS_KSTATS_GAUGES (\d+)", text, re.M)
    precheck = re.search(r"^#define SYSFS_KSTATS_PRECHECK(.*?)^#else", text,
                         re.S | re.M)
    if not func or not bound or not precheck:
        return None, None, ["synth_kstats, SYSFS_KSTATS_GAUGES or "
                            "SYSFS_KSTATS_PRECHECK not found"]
    own = set(re.findall(r'sizeof\("([\w.]+)=', precheck.group(1)))
    body = re.sub(r"/\*.*?\*/", "", func.group(0), flags=re.S)
    literals = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', body))
    total, problems = 0, []
    for line in literals.split("\\n"):
        m = re.fullmatch(r"([a-z_][\w.%]*)=%([a-z]+)", line)
        if not m:
            continue
        key, conv = m.groups()
        if key.startswith("soul.") or "%" in key or key in own:
            continue
        if conv not in WIDTH:
            problems.append(f"{key}: no width for %{conv}")
            continue
        total += len(key) + 1 + WIDTH[conv] + 1
    return total, int(bound.group(1)), problems


def documented_keys():
    """The keys in the first column of the "## Keys" table, with a <...>
    placeholder normalized to <>."""
    text = DOC.read_text()
    section = re.search(r"^## Keys\n(.*?)^## ", text, re.S | re.M)
    if not section:
        return None
    keys = set()
    # A row may document several keys at once: "| `a`, `b` | ...".
    for cell in re.findall(r"^\| (`[^|]*`) \|", section.group(1), re.M):
        for key in re.findall(r"`([^`]+)`", cell):
            keys.add(re.sub(r"<[^>]*>", "<>", key))
    return keys


def main():
    printed = printed_keys()
    if printed is None:
        print(f"check-kstats-keys: synth_kstats() not found in {SOURCE}", file=sys.stderr)
        return 1
    documented = documented_keys()
    if documented is None:
        print(f"check-kstats-keys: no '## Keys' section in {DOC}", file=sys.stderr)
        return 1
    rc = 0
    for key in sorted(printed - documented - PROSE_ONLY):
        print(f"check-kstats-keys: {key} is printed by sysfs.c but not in the "
              f"docs/kstats.md Keys table", file=sys.stderr)
        rc = 1
    for key in sorted(documented - printed):
        print(f"check-kstats-keys: {key} is in the docs/kstats.md Keys table but "
              f"sysfs.c does not print it", file=sys.stderr)
        rc = 1
    widest, bound, problems = gauge_bound()
    for problem in problems:
        print(f"check-kstats-keys: {problem}", file=sys.stderr)
        rc = 1
    if widest is not None and widest > bound:
        print(f"check-kstats-keys: the gauges take {widest} bytes at their "
              f"widest, past SYSFS_KSTATS_GAUGES ({bound})", file=sys.stderr)
        rc = 1
    if rc == 0:
        print(f"check-kstats-keys: ok ({len(printed)} keys, gauges at most "
              f"{widest} of {bound} bytes)")
    return rc


if __name__ == "__main__":
    sys.exit(main())
