#!/usr/bin/env python3
#
# sysconf()'s and pathconf()'s lists of valid names come from include/confname.h:
# with --emit [sysconf|pathconf], print one X(name) line for every _SC_* (or
# _PC_*) name the header defines with a number, which lib/libc's build turns
# into the cases of sysconf_name_valid() in lib/libc/posix/sysconf.c (or of
# valid_pathconf_name() in lib/libc/posix/fpathconf.c). An alias (a name
# defined as another name of the same family) is covered by its target.
#
# Without --emit, gate both lists: every define of the family, also one with no
# value or with parameters, must be a number or an alias that resolves to one
# (anything else would be left out of the list, and the call would fail that
# name with EINVAL), and the validity function must take its cases from the
# generated list rather than from a hand-written copy.
#
# SPDX-License-Identifier: Apache-2.0

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "include/confname.h"

# family: (name prefix, source file, validity function, generated header)
FAMILIES = {
    "sysconf": ("_SC_", "lib/libc/posix/sysconf.c", "sysconf_name_valid",
                "sysconf-names.h"),
    "pathconf": ("_PC_", "lib/libc/posix/fpathconf.c", "valid_pathconf_name",
                 "pathconf-names.h"),
}


def strip_comments(text):
    """Drop C comments, keeping their newlines, so a commented-out name counts
    as absent."""
    return re.sub(r"/\*.*?\*/|//[^\n]*",
                  lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)


def header_names(prefix):
    """The numeric names with prefix of confname.h in header order, or None
    after reporting a define that is neither a number nor an alias of one.
    Every define of the family counts, also one with no value or with
    parameters, so none is silently left out of the list."""
    names = []
    aliases = {}
    for name, rest in re.findall(rf"^[ \t]*#[ \t]*define[ \t]+({prefix}\w*)([^\n]*)",
                                 strip_comments(HEADER.read_text()), re.M):
        value = rest.strip()
        if not re.match(r"[ \t]", rest) or not value:
            print(f"check-sysconf-names: cannot classify '#define {name}{rest}'",
                  file=sys.stderr)
            return None
        if re.fullmatch(rf"{prefix}\w+", value):
            aliases[name] = value  # covered by its target, checked below
            continue
        if not re.fullmatch(r"(0[xX][0-9a-fA-F]+|\d+)[uUlL]*", value):
            print(f"check-sysconf-names: cannot classify '#define {name} {value}'",
                  file=sys.stderr)
            return None
        names.append(name)
    numeric = set(names)
    for name, target in aliases.items():
        seen = {name}
        while target in aliases and target not in seen:
            seen.add(target)
            target = aliases[target]
        if target not in numeric:
            print(f"check-sysconf-names: alias {name} does not resolve to a numeric "
                  f"{prefix} name", file=sys.stderr)
            return None
    return names


def check_family(family):
    """Gate one family; return the number of names, or None on failure."""
    prefix, source, func_name, generated = FAMILIES[family]
    names = header_names(prefix)
    if names is None:
        return None
    text = strip_comments((ROOT / source).read_text())
    func = re.search(rf"{func_name}\([^)]*\)\s*\{{(.*?)\n\}}", text, re.S)
    if not func:
        print(f"check-sysconf-names: {func_name}() not found", file=sys.stderr)
        return None
    body = func.group(1)
    if f'#include "{generated}"' not in body:
        print(f"check-sysconf-names: {func_name}() does not include {generated}",
              file=sys.stderr)
        return None
    listed = re.findall(rf"case\s+({prefix}\w+)\s*:", body)
    if listed:
        print(f"check-sysconf-names: {func_name}() also lists {', '.join(listed)} "
              f"by hand", file=sys.stderr)
        return None
    return len(names)


def main():
    args = sys.argv[1:]
    if args[:1] == ["--emit"] and len(args) <= 2:
        family = args[1] if len(args) == 2 else "sysconf"
        if family not in FAMILIES:
            print(f"check-sysconf-names: unknown family '{family}'", file=sys.stderr)
            return 2
        names = header_names(FAMILIES[family][0])
        if names is None:
            return 1
        print(f"/* Generated from include/confname.h by {Path(__file__).name}. */")
        for name in names:
            print(f"X({name})")
        return 0
    if args:
        print("usage: check-sysconf-names.py [--emit [sysconf|pathconf]]", file=sys.stderr)
        return 2
    counts = []
    for family in FAMILIES:
        count = check_family(family)
        if count is None:
            return 1
        counts.append(f"{count} {family}")
    print(f"check-sysconf-names: ok ({', '.join(counts)} names)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
