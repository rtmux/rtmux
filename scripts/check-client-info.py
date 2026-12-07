#!/usr/bin/env python3
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
"""Check that servers look a client up through ioserv_client_info().

connect_client_info() returns -1 with errno set, and connect_client_info_r()
the error negated: a handler that returns either as its status answers its
client with a wrong errno or a bogus count of reply parts.
"""
import pathlib
import re
import sys

TOP = pathlib.Path(__file__).resolve().parent.parent
CALL = re.compile(r"\bconnect_client_info(_r)?\s*\(\s*\w+\s*->[^;{]*")
# A comment or string, whichever comes first: "//" in a string starts no comment.
BLANKED = re.compile(r"""/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*'""", re.S)
ROOTS = ["servers", "userland", "lib/libc/ioserv"]


def main():
    bad = []
    for root in ROOTS:
        for path in sorted((TOP / root).rglob("*.c")):
            # Blank out comments and strings, keeping the lines as they were.
            blank = lambda m: re.sub(r"[^\n]", " ", m.group(0))
            text = BLANKED.sub(blank, path.read_text())
            for call in CALL.finditer(text):
                # The plain call is right where only its failure is tested.
                before = text[max(0, call.start() - 80) : call.start()]
                if not call.group(1) and not re.search(
                        r"(\breturn|[^=!<>]=)\s*\(?\s*$", before):
                    continue
                number = text.count("\n", 0, call.start()) + 1
                line = text.splitlines()[number - 1]
                bad.append(f"{path.relative_to(TOP)}:{number}: {line.strip()}")
    if bad:
        sys.exit("check-client-info: use ioserv_client_info() in\n" + "\n".join(bad))
    print("check-client-info: ok")


if __name__ == "__main__":
    main()
