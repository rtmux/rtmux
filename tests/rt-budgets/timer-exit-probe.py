#!/usr/bin/env python3
"""Emit a measurement-only patch for a disposable baseline or candidate tree.

Run in that tree: python3 /path/to/timer-exit-probe.py | git apply
After running --timer-target-lifecycle and --timer-exit-scan, verify the log with
python3 timer-exit-probe.py {baseline,candidate} CONSOLE_LOG.
"""

import difflib
import re
import sys
from pathlib import Path


def summarize(version, file):
    data = Path(file).read_text()
    phases = re.split(r"timer target lifecycle (zero begin|one begin|end)", data)
    if phases[1::2] != ["zero begin", "one begin", "end"]:
        sys.exit("expected a complete timer-target-lifecycle run")
    if (
        "=== Results: 2 tests, 2 passed, 0 failed, 0 gap, 0 skipped ==="
        not in phases[6]
    ):
        sys.exit("missing successful lifecycle result")
    for phase, text in zip(("zero", "one"), phases[2:6:2]):
        samples = re.findall(
            r"scan-sample pid=\d+ extent=(\d+) slots=(\d+) live=(\d+)", text
        )
        if len(samples) != 1:
            sys.exit(f"lifecycle {phase}: expected one worker exit")
        extent, slots, held = map(int, samples[0])
        walk = version == "baseline" or phase == "one"
        if (
            extent == 0
            or slots != (extent if walk else 0)
            or held != int(phase == "one")
        ):
            sys.exit(f"lifecycle {phase}: unexpected extent, visits or held timers")
        print(f"lifecycle {phase} extent={extent} slots={slots} held={held}")

    start = re.findall(r"timer-exit-scan pid=(\d+) row=(\w+)", data)
    if [row for _, row in start] != ["empty", "sibling", "one"]:
        sys.exit("expected exactly one complete three-row run")
    end = data.index("  PASS  workers exit with zero or one active timer target")
    if (
        "=== Results: 1 tests, 1 passed, 0 failed, 0 gap, 0 skipped ==="
        not in data[end:]
    ):
        sys.exit("missing successful fixture result")
    extent = 0
    for pid, row in start:
        begin = data.index(f"timer-exit-scan pid={pid} row={row}")
        following = data.find("timer-exit-scan pid=", begin + 1)
        text = data[begin : (following if following != -1 else end)]
        samples = [
            tuple(map(int, fields))
            for fields in re.findall(
                rf"scan-sample pid={pid} extent=(\d+) slots=(\d+) live=(\d+) cycles=(\d+)",
                text,
            )
        ]
        if len(samples) != 100:
            sys.exit(f"{row}: expected 100 samples, found {len(samples)}")
        size = samples[0][0]
        if row == "sibling":
            extent = size
        if (row == "empty" and size != 0) or (
            row != "empty" and (size < 48 or size != extent)
        ):
            sys.exit(f"{row}: unexpected vector extent {size}")
        walk = version == "baseline" or row == "one"
        slots = size if walk else 0
        held = 12 if walk and row != "empty" else 0
        if any(sample[:3] != (size, slots, held) for sample in samples):
            sys.exit(f"{row}: unexpected vector extent or walk counts")
        cycles = sorted(sample[3] for sample in samples)
        locks = held + int(version == "candidate")
        print(
            f"{row} extent={size} slots={slots} wheel_locks={locks} n=100 "
            f"p99={cycles[98]} max={cycles[99]}"
        )


if len(sys.argv) != 1:
    if len(sys.argv) != 3 or sys.argv[1] not in ("baseline", "candidate"):
        sys.exit(__doc__)
    summarize(*sys.argv[1:])
    sys.exit(0)

name = "kernel/thread/lifecycle.c"
source = Path(name).read_text()
function = source.index("void rdecl thread_exit_handover(")
unlock = "    kspinlock_unlock(&prp->vec_slock);\n"
start = source.index(unlock, function) + len(unlock)
# The baseline and candidate trees may pass the hook different arguments.
end = source.index("    inject_exit_handed_over(prp", start)
scan = []
for line in source[start:end].splitlines(keepends=True):
    indent = line[: len(line) - len(line.lstrip())]
    if line.strip() == "timer_exit_handover(tip, prp, thp);":
        scan.append(indent + "live++;\n")
    scan.append(line)
    if line.strip() == "ktimer_t *tip = timer_hold(prp, i);":
        scan.append(indent + "slots++;\n")
assert sum("slots++" in line for line in scan) == 1
assert sum("live++" in line for line in scan) == 1

before = """
    unsigned slots = 0, live = 0;
    uint64_t start = clock_cycles();
"""
after = """
    uint64_t elapsed = clock_cycles() - start;
    kprintf("scan-sample pid=%d extent=%u slots=%u live=%u cycles=%lu\\n",
            (int) prp->pid, (unsigned) prp->timers.nentries, slots, live,
            (unsigned long) elapsed);
"""
patched = source[:start] + before + "".join(scan) + after + source[end:]
print(
    "".join(
        difflib.unified_diff(
            source.splitlines(True),
            patched.splitlines(True),
            fromfile=f"a/{name}",
            tofile=f"b/{name}",
        )
    ),
    end="",
)
