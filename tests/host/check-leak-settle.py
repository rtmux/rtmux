#!/usr/bin/env python3
"""Build the actual userland functions with controlled read and gauge inputs."""
# SPDX-License-Identifier: Apache-2.0
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
TESTS = ROOT / "tests/host"


def function(path, signature):
    source = (ROOT / path).read_text()
    start = source.index(signature)
    return source[start:source.index("\n}", start) + 2] + "\n"


def run_fixture(directory, name):
    binary = directory / name
    cmd = shlex.split(os.environ.get("HOST_CC", "cc")) + [
        "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(directory),
        str(TESTS / ("test-" + name + ".c")), "-o", str(binary),
    ]
    subprocess.run(cmd, check=True)
    return subprocess.run([str(binary)], text=True, capture_output=True,
                          timeout=10)


def valid_settle(result):
    out = result.stdout
    return (result.returncode == 0 and
            "suite=after-broken gauge" not in out and
            all("suite=after-reset-" + str(i) + " gauge" not in out
                for i in range(3)) and
            "suite=healthy-change gauge soul.x.used 10 -> 11" in out and
            "suite=new-name gauge" not in out and
            "suite=fewer-pools gauge" not in out and
            "suite=live-change gauge thread.live 1 -> 2" in out and
            "leak settle fault controls: PASS" in out)


def main():
    source = (ROOT / "tests/userland/leak.c").read_text()
    for definition in (r"\bKS_POOLS\s*=\s*32\b", r"\bKS_BUF\s*=\s*4096\b",
                       r"struct pool_gauge\s*\{\s*char name\[48\];\s*long base;\s*\};"):
        if not re.search(definition, source):
            raise SystemExit("pool gauge fixture definitions need updating")
    settle = function("tests/userland/leak.c", "void leak_suite_delta(")
    reader = function("tests/userland/notifications.c", "int kstats_read(")
    with tempfile.TemporaryDirectory(prefix="rtmux-leak-settle-") as tmp:
        directory = Path(tmp)
        settle_inc = directory / "leak-settle.inc"
        read_inc = directory / "kstats-read.inc"
        settle_inc.write_text(settle)
        read_inc.write_text(reader)
        good = run_fixture(directory, "leak-settle")
        if not valid_settle(good):
            raise SystemExit("leak settle fixture failed:\n" + good.stdout + good.stderr)
        good = run_fixture(directory, "kstats-read")
        if good.returncode:
            raise SystemExit("kstats reader fixture failed:\n" + good.stdout + good.stderr)

        mutants = (
            # The old bytewise comparison sees unused name bytes as changed.
            ("bytewise comparison",
             "same = cur[i].base == again[i].base &&\n"
             "                       !strcmp(cur[i].name, again[i].name);",
             "same = !memcmp(&cur[i], &again[i], sizeof cur[i]);"),
            # A failed sample must not leave the next suite a stale baseline.
            ("stale baseline", "read_failed:\n    have_before = 0;", "read_failed:"),
            ("open failure reset", "    if (fd < 0) {\n        have_before = 0;",
             "    if (fd < 0) {"),
            ("unsettled reset", "    if (!settled) {\n        have_before = 0;",
             "    if (!settled) {"),
            ("invalid snapshot reset", "invalid_snapshot:\n    have_before = 0;",
             "invalid_snapshot:"),
            ("unsettled live-thread", "int same = live_cur == live;", "int same = 1;"),
            ("unsettled pool name", "!strcmp(cur[i].name, again[i].name);", "1;"),
            ("unsettled pool count", "if (again_n == n) {", "if (1) {"),
            ("changed pool count", "int same_names = n == before_n;",
             "int same_names = ((void) before_n, 1);"),
        )
        for name, text, mutant in mutants:
            if settle.count(text) != 1:
                raise SystemExit(name + " anchor changed; update negative control")
            settle_inc.write_text(settle.replace(text, mutant))
            if valid_settle(run_fixture(directory, "leak-settle")):
                raise SystemExit(name + " mutant unexpectedly passed")

        mutants = (
            # Returning partial input after a read error must not look successful.
            ("partial-read",
             "    if (n < 0) {\n        buf[0] = '\\0';\n        return -1;\n    }",
             "    /* simulated old partial-read bug */"),
            ("EINTR", "        if (n < 0 && errno == EINTR)\n            continue;\n", ""),
        )
        for name, text, mutant in mutants:
            if reader.count(text) != 1:
                raise SystemExit(name + " anchor changed; update negative control")
            read_inc.write_text(reader.replace(text, mutant))
            if run_fixture(directory, "kstats-read").returncode == 0:
                raise SystemExit(name + " mutant unexpectedly passed")
    print("leak settle and kstats read: PASS (including negative controls)")


if __name__ == "__main__":
    main()
