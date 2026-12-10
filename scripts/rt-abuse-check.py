#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""rt-abuse-check: the verdict on an rt-abuse console log.

  rt-abuse-check.py [--deadline-only] LOG

--deadline-only judges a log whose only failure is missed deadlines (the guest's
"deadline-only failure" line, a FAIL verdict): the lateness bounds are not
enforced, every other contract is. qemu-regress.sh then asks the host audit.

The guest (tests/userland/rt-abuse.c) reports what it saw; this holds the
contract on its own, so a guest that relaxed a bound still fails:

- the event story, read through scripts/rtmux-events.py against
  docs/event-format.md, in exactly this order and with nothing else of its
  kinds in between: the critical task starts; the server is denied an
  authority it was never granted; it faults and is reaped; its old connection
  fails closed; the second generation is denied the same authority; the
  restart is applied; the critical task carries on to its last period; every
  hart answers. No FATAL, hartwatch or liveness event anywhere;
- the critical task's figures: PERIODS periods of PERIOD_NS, no deadline
  missed (a wake more than BUDGET_NS late), the window from the fault to the
  restart covered and within the budget, half of the run after it;
- the load ran inside that window: every hog, the crash storm (every child
  reaped with its kind's signal, or refused (ENOMEM) or excused by the fill, the
  outcomes adding up to the children), verified NVMe writes, console lines, and
  a fill that the filesystem refused and whose memory was free again within
  FILL_RECOVER_MS of its release;
- the counters: kheap.rt_allocs did not move, the kernel object gauges
  settled, the logger stayed the same process and recorded the recovery.

The timing figures are QEMU functional numbers; docs/rt-budgets.md says where
the budget comes from.
"""

import json
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# The QEMU functional budget, twice the worst case measured (docs/rt-budgets.md,
# the rt-abuse blocks); the same figure as RTA_BUDGET_NS in tests/userland/rt-abuse.c.
BUDGET_NS = 20000000
PERIODS = 10000
PERIOD_NS = 1000000
PRIORITY = 60
HOGS = 9
# How long the fill's memory may take to be free again after its release; the
# same figure as RTA_FILL_RECOVER_MS in tests/userland/rt-abuse.c.
FILL_RECOVER_MS = 1000

# (what, kind, required fields) in order.
STORY = [
    ("start", "critical-task", {"phase": "start"}),
    ("capability denial", "fault-event",
     {"event_id": "invalid-capability", "severity": "deny",
      "subject": "rt-abuse-server", "cause": "withheld-ipc-cap",
      "action": "return-EPERM", "authority_delta": "none"}),
    ("fault", "fault-event",
     {"event_id": "server-crash", "severity": "service-fatal",
      "subject": "rt-abuse-server", "cause": "SIGSEGV", "action": "reaped",
      "authority_delta": "none"}),
    ("stale connection fails closed", "fault-event",
     {"event_id": "invalid-capability", "severity": "deny",
      "subject": "rt-abuse-supervisor", "cause": "stale-connection",
      "action": "return-EBADF", "authority_delta": "none"}),
    ("second generation denied", "fault-event",
     {"event_id": "invalid-capability", "severity": "deny",
      "subject": "rt-abuse-server", "cause": "withheld-ipc-cap",
      "action": "return-EPERM", "authority_delta": "none"}),
    ("recovery applied", "fault-event",
     {"event_id": "server-crash", "severity": "service-fatal",
      "subject": "rt-abuse-server", "action": "restarted",
      "authority_delta": "none"}),
    ("scheduler continuing", "critical-task", {"phase": "continuing"}),
    ("kernel alive", "kernel-alive", {"gauges": "settled"}),
]
STORY_KINDS = {kind for _, kind, _ in STORY}
FORBIDDEN = {"FATAL", "hartwatch", "liveness"}


class Fail(Exception):
    pass


def need(cond, msg):
    if not cond:
        raise Fail(msg)


def kv(lines, prefix):
    """key=value pairs of the one line in lines that starts with prefix."""
    found = [line for line in lines if line.startswith(prefix)]
    need(len(found) == 1, f"{len(found)} '{prefix}' lines, want 1")
    return dict(tok.split("=", 1) for tok in found[0].split() if "=" in tok)


def num(d, key, what):
    need(key in d and re.fullmatch(r"-?\d+", d[key]), f"{what}: no integer {key}")
    return int(d[key])


def events(log):
    out = subprocess.run([sys.executable, str(ROOT / "scripts/rtmux-events.py"), "parse", log],
                         check=True, capture_output=True, text=True).stdout
    return [json.loads(l) for l in out.splitlines()]


def check_story(recs):
    bad = [r for r in recs if r["kind"] in FORBIDDEN]
    need(not bad, f"{bad[0]['kind']} at line {bad[0]['line']}" if bad else "")
    seen = [r for r in recs if r["kind"] in STORY_KINDS and r.get("source") == "userland"]
    need(len(seen) == len(STORY),
         f"{len(seen)} story events, want {len(STORY)}: " +
         ", ".join(f"{r['kind']}@{r['line']}" for r in seen))
    for (what, kind, want), rec in zip(STORY, seen):
        fields = dict(rec.get("fields", []))
        need(rec["kind"] == kind and all(fields.get(k) == v for k, v in want.items()),
             f"event {STORY.index((what, kind, want)) + 1} ({what}) is line {rec['line']}: "
             f"{rec['raw'].rstrip()}")
    return [dict(r.get("fields", [])) for r in seen]


def check(log, deadline_only=False):
    recs = events(log)
    story = check_story(recs)
    lines = [r["raw"].rstrip("\r\n") for r in recs]

    s = kv(lines, "rt-abuse: policy=")
    need(s.get("policy") == "SCHED_FIFO" and num(s, "priority", "summary") == PRIORITY,
         "the critical task did not run SCHED_FIFO at its priority")
    need(num(s, "iterations", "summary") == PERIODS, "wrong number of periods")
    need(num(s, "period_ns", "summary") == PERIOD_NS, "wrong period")
    need(num(s, "budget_ns", "summary") == BUDGET_NS,
         f"the guest's budget is {s.get('budget_ns')} ns, not {BUDGET_NS}")
    max_ns, p99, win_max = (num(s, k, "summary") for k in ("max_ns", "p99_ns", "window_max_ns"))
    min_ns = num(s, "min_ns", "summary")
    need(0 <= min_ns <= p99 <= max_ns and 0 <= win_max <= max_ns,
         "the lateness figures are not ordered 0 <= min <= p99 <= max, window <= max")
    misses = num(s, "misses", "summary")
    if deadline_only:
        need(misses > 0 and max_ns > BUDGET_NS, "no deadline miss to audit")
    else:
        need(misses == 0, f"{misses} deadlines missed")
        need(max_ns <= BUDGET_NS, f"max lateness {max_ns} ns over the {BUDGET_NS} ns budget")
    need(num(s, "window_periods", "summary") > 0, "no period fell inside the fault and restart")
    if not deadline_only:
        need(win_max <= BUDGET_NS, f"lateness {win_max} ns in the fault window over the budget")
    need(num(s, "after_recovery", "summary") >= PERIODS // 2,
         "under half of the run came after the recovery")
    start, cont, alive = story[0], story[6], story[7]
    need(start.get("pid") == cont.get("pid"), "start and continuing name different tasks")
    for k in ("periods", "budget_ns"):
        need(start.get(k) == s.get({"periods": "iterations"}.get(k, k)),
             f"the start event's {k} disagrees with the summary")
    for k in ("misses", "max_ns", "window_max_ns", "after_recovery"):
        need(cont.get(k) == s.get(k), f"the continuing event's {k} disagrees with the summary")

    ld = kv(lines, "rt-abuse load: ")
    need(num(ld, "hogs", "load") == HOGS and num(ld, "idle_hogs", "load") == 0,
         "a hog did not run inside the window")
    need(num(ld, "crash_children", "load") > 0 and num(ld, "crash_reaped", "load") > 0,
         "the crash storm did not run inside the window")
    need(num(ld, "crash_wrong", "load") == 0, "a crash child was not reaped with its signal")
    # every child lands in exactly one outcome (the guest counts a child and
    # its outcome together), so the outcomes add up to the children
    outcomes = [num(ld, k, "load") for k in ("crash_reaped", "crash_refused",
                                              "crash_excused", "crash_wrong")]
    need(min(outcomes) >= 0 and sum(outcomes) == num(ld, "crash_children", "load"),
         f"the crash outcomes {'+'.join(map(str, outcomes))} do not account for "
         f"{ld['crash_children']} crash children")
    need(num(ld, "nvme_verified", "load") > 0 and num(ld, "nvme_bad", "load") == 0 and
         ld.get("nvme_errno") == "none", "NVMe traffic failed or did not run")
    need(num(ld, "console_lines", "load") > 0, "no console writes inside the window")
    need(num(ld, "fill_bytes", "load") > 0 and ld.get("fill_errno") in ("ENOSPC", "ENOMEM") and
         num(ld, "fill_released", "load") == 1, "the filesystem fill did not reach refusal")
    need(num(ld, "fill_recovered", "load") == 1,
         f"the fill's memory was not free again {ld.get('fill_recover_ms')} ms after its release")
    recover_ms = num(ld, "fill_recover_ms", "load")
    need(0 <= recover_ms <= FILL_RECOVER_MS,
         f"the fill's memory took {recover_ms} ms to come back, not 0 to {FILL_RECOVER_MS} ms")

    sc = kv(lines, "rt-abuse scenario: ")
    need(num(sc, "gen1", "scenario") > 0 and num(sc, "gen2", "scenario") > 0 and
         sc["gen1"] != sc["gen2"], "the restart did not start a new process")
    need(num(sc, "gen1_signal", "scenario") == 11 and num(sc, "gen2_answer", "scenario") == 2,
         "generation 1 did not die of SIGSEGV or generation 2 did not answer")
    need(num(sc, "logger_before", "scenario") > 0 and sc["logger_before"] == sc["logger_after"]
         and num(sc, "logged", "scenario") == 1, "the logger did not record the recovery")
    # The load figures are read between snap_from and snap_to, so both lie
    # inside the critical task's run, around the scenario and the fill.
    ph = kv(lines, "rt-abuse phases: ")
    order = [num(ph, k, "phases") for k in ("snap_from", "contain_from", "contain_to",
                                             "fill_from", "fill_to", "snap_to")]
    need(0 < order[0] and order == sorted(order) and order[4] < order[5] < PERIODS,
         "the scenario and then the fill did not both run inside the critical task's run")

    h = kv(lines, "RTMux rt-abuse: kheap.rt_allocs ")
    need(num(h, "before", "kheap") == num(h, "after", "kheap"),
         f"{int(h['after']) - int(h['before'])} kernel heap allocation(s) on a realtime path")
    harts = num(alive, "harts", "kernel-alive")
    need(harts > 0 and num(alive, "answered", "kernel-alive") == harts,
         "a hart did not answer after the abuse")
    cpus = os.environ.get("CPUS")
    need(not cpus or int(cpus) == harts, f"{harts} harts online, CPUS={cpus}")
    verdict = "FAIL" if deadline_only else "PASS"
    if deadline_only:
        need("rt-abuse: deadline-only failure" in lines, "no guest deadline-only failure line")
    need(lines.count(f"RTMux rt-abuse verdict: {verdict}") == 1, f"no guest {verdict} verdict")

    print(f"rt-abuse-check: ok ({PERIODS} periods of {PERIOD_NS} ns on {harts} harts, "
          f"max {max_ns} ns, p99 {p99} ns, fault window max {win_max} ns, budget {BUDGET_NS} ns, "
          f"{misses} misses; {ld['crash_children']} crash children, {ld['fill_bytes']} bytes filled, "
          f"TCG cache {os.environ.get('EMU_TCG_TB_SIZE', 'default')} MiB)")


def main(argv):
    if len(argv) not in (2, 3) or (len(argv) == 3 and argv[1] != "--deadline-only"):
        print(__doc__.strip().splitlines()[2], file=sys.stderr)
        return 2
    try:
        check(argv[-1], deadline_only=len(argv) == 3)
    except Fail as exc:
        print(f"rt-abuse-check: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
