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
    if rc == 0:
        print(f"check-kstats-keys: ok ({len(printed)} keys)")
    return rc


if __name__ == "__main__":
    sys.exit(main())
