#!/usr/bin/env python3
#
# Gate strerror()'s messages: every error number include/errno.h defines must
# be a case of errmsg() in lib/libc/stdio/strerror.c, and errmsg() must name
# nothing the header does not define. An alias (a name defined as another E*
# name, as EWOULDBLOCK is EAGAIN) is covered by its target, which must resolve
# to a numbered error; a define with no value is refused. Without this, a new
# errno would print as "Unknown error N".
#
# SPDX-License-Identifier: Apache-2.0

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "include/errno.h"
SOURCE = ROOT / "lib/libc/stdio/strerror.c"


def strip_comments(text):
    """Drop C comments, keeping their newlines, so a commented-out name counts
    as absent."""
    return re.sub(r"/\*.*?\*/|//[^\n]*",
                  lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)


def main():
    header = set()
    aliases = {}
    for name, rest in re.findall(r"^[ \t]*#[ \t]*define[ \t]+(E[A-Z0-9]+)\b([^\n]*)",
                                 strip_comments(HEADER.read_text()), re.M):
        value = rest.strip()
        if re.fullmatch(r"E[A-Z0-9]+", value):
            aliases[name] = value  # covered by its target, checked below
            continue
        if not re.fullmatch(r"\d+", value) or not re.match(r"[ \t]", rest):
            print(f"check-strerror-names: cannot classify '#define {name}{rest}'",
                  file=sys.stderr)
            return 1
        header.add(name)
    for name, target in aliases.items():
        seen = {name}
        while target in aliases and target not in seen:
            seen.add(target)
            target = aliases[target]
        if target not in header:
            print(f"check-strerror-names: alias {name} does not resolve to a "
                  f"numbered error", file=sys.stderr)
            return 1
    text = strip_comments(SOURCE.read_text())
    func = re.search(r"errmsg\(int err\)\s*\{(.*?)\n\}", text, re.S)
    if not func:
        print("check-strerror-names: errmsg() not found", file=sys.stderr)
        return 1
    listed = set(re.findall(r"case\s+(E[A-Z0-9]+)\s*:", func.group(1)))
    missing, extra = sorted(header - listed), sorted(listed - header)
    for name in missing:
        print(f"check-strerror-names: {name} is in errno.h but has no message",
              file=sys.stderr)
    for name in extra:
        print(f"check-strerror-names: {name} has a message but is not in errno.h",
              file=sys.stderr)
    if missing or extra:
        return 1
    print(f"check-strerror-names: ok ({len(header)} names)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
