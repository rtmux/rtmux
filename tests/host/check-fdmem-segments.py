#!/usr/bin/env python3
"""Run the real segment wrappers and cleaner close gap with a fake clock."""
import os
import resource
import re
from pathlib import Path
import shlex
import signal
import subprocess
import tempfile

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "servers/roottask/mem/vm-fd.c"
TEST = ROOT / "tests/host/test-fdmem-segments.c"
source = SOURCE.read_text()


def function(signature):
    start = source.index(signature)
    end = source.index("\n}", start) + 2
    return source[start:end] + "\n"


parts = {
    "begin": function("static void fdmem_hold_begin(void)"),
    "end": function("static void fdmem_hold_end(void)"),
    "lock": function("static inline void fdmem_lock(void)"),
    "unlock": function("static inline void fdmem_unlock(void)"),
    "wait": function("static inline void fdmem_wait(void)"),
}
# Require the complete close-lock protocol in the actual successful cleaner
# branch; run its contiguous unlock/close/relock sequence in the fixture.
scan_start = source.index("int fd = obp->fdmem.fd;")
scan_end = source.index("pthread_cond_broadcast(&fdmem_condvar);", scan_start)
cleaner = source[scan_start:scan_end + len("pthread_cond_broadcast(&fdmem_condvar);")]
protocol = re.compile(
    r"atomic_add\(&fdmem_holds\.close, 1\);\s*"
    r"(?P<gap>fdmem_unlock\(\);\s*close\(fd\);\s*fdmem_lock\(\);)\s*"
    r"atomic_sub\(&fdmem_holds\.close, 1\);\s*"
    r"pthread_cond_broadcast\(&fdmem_condvar\);")
match = protocol.search(cleaner)
if not match or len(protocol.findall(cleaner)) != 1:
    raise SystemExit("cleaner close protocol changed; update the direct test")
gap = match.group("gap")
parts["close"] = "static void fdmem_test_cleaner_close(int fd)\n{\n    " + gap + "\n}\n"
mutations = (
    ("wait-end", "wait", (("    fdmem_hold_end();\n", ""),), "wait", b"crashcheck: fdmem_hold_active"),
    ("wait-begin", "wait", (("    fdmem_hold_begin();\n", ""),), "wait", b"crashcheck: !fdmem_hold_active"),
    ("wait-both", "wait", (("    fdmem_hold_end();\n", ""), ("    fdmem_hold_begin();\n", "")), "wait", b"check: fdmem_precheck_stats.hold_ticks == 95"),
    ("close-unlock", "close", (("fdmem_unlock();\n", ""),), "close", b"check: fdmem_hold_active == 0"),
    ("close-lock", "close", (("fdmem_lock();\n", ""),), "close", b"crashcheck: !fdmem_hold_active"),
    ("lock-begin", "lock", (("    fdmem_hold_begin();\n", ""),), "close", b"crashcheck: !fdmem_hold_active"),
    ("unlock-end", "unlock", (("    fdmem_hold_end();\n", ""),), "close", b"check: fdmem_hold_active == 0"),
    ("backwards-clamp", "end", (("elapsed = end >= fdmem_hold_start ? end - fdmem_hold_start : 0;", "elapsed = end - fdmem_hold_start;"),), "backwards", b"check: fdmem_precheck_stats.hold_ticks == 0"),
    ("backwards-count", "end", (("    if (end < fdmem_hold_start)\n        __atomic_store_n(&s->hold_clock_backwards, s->hold_clock_backwards + 1,\n                         __ATOMIC_RELAXED);\n", ""),), "backwards", b"check: fdmem_precheck_stats.hold_clock_backwards == 1"),
    ("total", "end", (("    __atomic_store_n(&s->hold_ticks, s->hold_ticks + elapsed, __ATOMIC_RELAXED);\n", ""),), "wait", b"check: fdmem_precheck_stats.hold_ticks == 95"),
    ("last-instead-of-total", "end", (("s->hold_ticks + elapsed", "elapsed"),), "wait", b"check: fdmem_precheck_stats.hold_ticks == 95"),
    ("first-instead-of-max", "end", (("if (elapsed > s->hold_max_ticks)", "if (!s->hold_max_ticks)"),), "wait", b"check: fdmem_precheck_stats.hold_max_ticks == 50"),
    ("last-instead-of-max", "end", (("if (elapsed > s->hold_max_ticks)", "if (1)"),), "wait", b"check: fdmem_precheck_stats.hold_max_ticks == 50"),
    ("sequence", "end", (("    (void) __atomic_add_fetch(&fdmem_hold_seq, 1, __ATOMIC_SEQ_CST);\n    __atomic_thread_fence(__ATOMIC_RELEASE);", "    __atomic_thread_fence(__ATOMIC_RELEASE);"),), "wait", b"check: fdmem_hold_seq == expected * 2"),
    ("maximum", "end", (("    if (elapsed > s->hold_max_ticks)\n        __atomic_store_n(&s->hold_max_ticks, elapsed, __ATOMIC_RELAXED);\n", ""),), "wait", b"check: fdmem_precheck_stats.hold_max_ticks == 50"),
)

compiler = shlex.split(os.environ.get("HOST_CC", "cc"))
with tempfile.TemporaryDirectory(prefix="fdmem-segments-") as directory:
    tmp = Path(directory)

    def build(changes, output):
        (tmp / "fdmem-segments.inc").write_text("\n".join(changes.values()))
        subprocess.run(compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror",
                                  "-pthread", "-I", str(tmp), str(TEST),
                                  "-o", str(output)], check=True)

    executable = tmp / "test"
    build(parts, executable)
    for case in ("wait", "close", "backwards"):
        subprocess.run([str(executable), case], check=True, timeout=10)
    for name, part, replacements, case, expected in mutations:
        mutant = dict(parts)
        for text, replacement in replacements:
            if mutant[part].count(text) != 1:
                raise SystemExit(f"mutation {name} no longer targets exactly one statement")
            mutant[part] = mutant[part].replace(text, replacement, 1)
        build(mutant, executable)
        result = subprocess.run([str(executable), case], capture_output=True, timeout=10)
        if result.returncode != -signal.SIGABRT or expected not in result.stderr.splitlines():
            raise SystemExit(f"mutation {name} failed for the wrong reason: {result.returncode} {result.stderr!r}")
        print(f"fdmem segment mutation {name}: rejected")
