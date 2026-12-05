#!/usr/bin/env python3
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
"""Check that the boot scripts only use test expressions the shell implements.

sh's test takes an expression it does not know for a non-empty string, so such a
condition is always true. Scripts named on the command line are checked instead.
"""
import pathlib
import re
import shlex
import sys

TOP = pathlib.Path(__file__).resolve().parent.parent
SHELL = TOP / "userland/utils/sh.c"
SCRIPTS = ["userland/init", "userland/utils/sysinit/level1.sh"]
# A word after one of these begins a command.
OPENERS = {"if", "while", "until", "elif", "then", "else", "do", "{", "!", "command"}
# Punctuation in quotes is an operand, which the split into words would lose.
QUOTED = re.compile(r"""(["'])[();<>|&]+\1""")
ASSIGNMENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*=")
CLOSERS = {"test": None, "[": "]", "[[": "]]"}


BOUNDARY = re.compile(r"[;|(]|&&")


def separator(word):
    return bool(word) and set(word) <= set("();<>|&")


def words(line):
    line = QUOTED.sub("quoted-punctuation", line)
    # sh takes 1 and 2 where a word begins and a > follows as a file descriptor.
    line = re.sub(r"(?<![^\s;&|()])[12](?=>)", "", line)
    lexer = shlex.shlex(line, posix=True, punctuation_chars=True)
    lexer.whitespace_split = True
    return list(lexer)


def redirection(word):
    return separator(word) and bool(set(word) & set("<>"))


def starts_command(tokens, at):
    """Whether the word at that index is where a command begins."""
    # Redirections may come before the command name.
    while at >= 2 and redirection(tokens[at - 2]) and not separator(tokens[at - 1]):
        at -= 2
        if BOUNDARY.search(tokens[at]):
            return True  # as in ";>file", where the redirection ends a command
    if at and redirection(tokens[at - 1]) and not BOUNDARY.search(tokens[at - 1]):
        return False  # the file of a redirection
    if not at or separator(tokens[at - 1]):
        return True
    before = tokens[at - 1]
    wraps = before in OPENERS or ASSIGNMENT.match(before)
    return bool(wraps) and starts_command(tokens, at - 1)


def expressions(tokens):
    """The operands of each test command among the words of one line."""
    for at, word in enumerate(tokens):
        if word not in CLOSERS:
            continue
        if not starts_command(tokens, at):
            continue
        operands = []
        target = False
        for operand in tokens[at + 1 :]:
            if target:
                target = False  # the file of a redirection
                continue
            if redirection(operand):
                target = True
                continue
            if operand == CLOSERS[word] or separator(operand):
                break
            operands.append(operand)
        yield operands


def implemented(operands, unary, binary):
    if len(operands) < 2:
        return operands != ["!"]
    if len(operands) == 2:
        return operands[0] in unary
    if operands[1] == "quoted-punctuation":
        return False
    return len(operands) == 3 and operands[1] in binary


def main():
    source = SHELL.read_text()
    body = source[source.index("static int builtin_test(") :]
    body = body[: body.index("\n}\n")]
    unary = set(re.findall(r'!strcmp\(argv\[off\], "(-[a-z])"\)', body))
    binary = set(re.findall(r'!strcmp\(argv\[off \+ 1\], "([^"]+)"\)', body))
    integers = body[body.index("iops[] = {") :]
    binary |= set(re.findall(r'"(-[a-z]+)"', integers[: integers.index("}")]))
    if not unary or not binary:
        sys.exit("check-sh-test-ops: no operators found in builtin_test")
    bad = []
    for name in sys.argv[1:] or [str(TOP / script) for script in SCRIPTS]:
        pending = ""
        lines = pathlib.Path(name).read_text().splitlines()
        for number, line in enumerate(lines, 1):
            pending += line
            if pending.endswith("\\"):
                pending = pending[:-1]
                continue
            try:
                tokens = words(pending)
            except ValueError:
                pending += "\n"  # a quoted string that goes on
                continue
            pending = ""
            for operands in expressions(tokens):
                if not implemented(operands, unary, binary):
                    bad.append(f"{name}:{number}: test {' '.join(operands)}")
        if pending:
            bad.append(f"{name}: unterminated quote")
    if bad:
        sys.exit("check-sh-test-ops: sh does not implement\n" + "\n".join(bad))
    print(f"check-sh-test-ops: ok ({' '.join(sorted(unary | binary))})")


if __name__ == "__main__":
    main()
