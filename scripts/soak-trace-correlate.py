#!/usr/bin/env python3
"""Correlate a one-hart soak-kcall diagnostic capture, not prove completeness."""

import argparse
import re
import sys

from rt_trace_common import cycles_to_ns, read_cycles_per_sec, trace_class, trace_event

RAW = re.compile(r"tracelogger: buf \d+ ev \d+ header=(0x[0-9a-fA-F]+|\d+) "
                 r"d=(0x[0-9a-fA-F]+|\d+),(0x[0-9a-fA-F]+|\d+),"
                 r"(0x[0-9a-fA-F]+|\d+)\s*$")
ANCHOR = re.compile(r"tracelogger: anchor mono_ns=(\d+) rdtime_before=(\d+) "
                    r"rdtime_after=(\d+) slow_ticks=(\d+)\s*$")
EPISODE = re.compile(r"soak critical: late episode t_ms=(-?\d+) deadline_ns=(\d+) "
                     r"worst_ns=(\d+) periods=(\d+)\s*$")
ORIGIN = re.compile(r"soak: time origin mono_ns=(\d+)\s*$")
SUITE = re.compile(r"^lap=(\d+) suite=(\S+) phase=(start|end) mono_ns=(\d+)\s*$")
EPISODE_COUNT = re.compile(r"soak critical: episodes=(\d+)\s*$")
CRITICAL_START = re.compile(r"critical-task phase=start .*period_ns=(\d+) budget_ns=\d+\s*$")
CRITICAL_END = re.compile(r"critical-task phase=continuing .*mono_ns=(\d+)\s*$")
TRACE_STOP = re.compile(r"tracelogger: capture stopping mono_ns=(\d+)\s*$")
WORD = 1 << 32
CPU_COUNT = re.compile(r"\binit_cpuinfo:\s+(\d+) CPUs?\b")
ONLINE_HARTS = re.compile(r"\bsmp:\s+(\d+) harts? online\b")


def unwrap(low, reference):
    """Assume control and event order; stale records can be indistinguishable."""
    candidate = (reference & ~(WORD - 1)) | low
    if candidate < reference:
        raise ValueError("trace timestamp predates control; lost wrap or reordered event "
                         "(including a preempted emitter)")
    return candidate


def correlate(path):
    rate = read_cycles_per_sec(path)
    if not rate:
        raise ValueError("missing timebase rate (init_qtime cycles_per_sec)")
    if 1000000000 % rate:
        raise ValueError("timebase cannot be mapped exactly with this diagnostic")
    with open(path, encoding="utf-8", errors="replace") as source:
        lines = source.read().splitlines()
    configured = [int(match.group(1)) for line in lines
                  if (match := CPU_COUNT.search(line))]
    online = [int(match.group(1)) for line in lines
              if (match := ONLINE_HARTS.search(line))]
    # The trace clock subtracts a per-CPU offset, unlike rdtime. The offsets
    # are zero-initialized, and the sole offset is also normalized to zero
    # when SMP offset handling is compiled in. Observing only CPU0 records
    # does not prove a one-processor boot or a zero offset on an SMP boot.
    # A UP build does not emit the SMP online line; the configured CPU count
    # still proves there cannot be an additional hart.
    if configured != [1] or online not in ([], [1]):
        raise ValueError("expected exactly one configured hart and at most one online hart")
    anchors = [(index, match) for index, line in enumerate(lines)
               if (match := ANCHOR.search(line))]
    if len(anchors) != 1:
        raise ValueError("expected exactly one trace clock anchor")
    anchor_index, anchor = anchors[0]
    mono, before, after, threshold = map(int, anchor.groups())
    if after < before or not threshold:
        raise ValueError("invalid clock anchor")
    reference = None
    first_control = None
    control_times = []
    pending_max = None
    observed_ends = []
    calls = []
    episodes = []
    suites = []
    starts = {}
    losses = []
    passed = False
    episode_count = None
    period = None
    critical_end_index = None
    trace_end_index = None
    trace_stop_index = None
    critical_end = None
    trace_stop = None
    origin = None
    for line_index, line in enumerate(lines):
        if "tracelogger: FAIL" in line or re.search(r"INSTR: dropped [1-9]\d*\b", line):
            losses.append(line.strip())
        if line.strip() == "tracelogger: PASS":
            if passed:
                losses.append("multiple tracer PASS markers")
            passed = True
            trace_end_index = line_index
        match = CRITICAL_END.search(line)
        if match:
            if critical_end is not None:
                losses.append("multiple critical task end markers")
            critical_end_index = line_index
            critical_end = int(match.group(1))
        match = TRACE_STOP.search(line)
        if match:
            if trace_stop is not None:
                losses.append("multiple trace stop markers")
            trace_stop = int(match.group(1))
            trace_stop_index = line_index
        match = CRITICAL_START.search(line)
        if match:
            if period is not None:
                raise ValueError("multiple critical-task starts")
            if line_index <= anchor_index:
                raise ValueError("trace anchor does not precede critical-task start")
            period = int(match.group(1))
        match = EPISODE.search(line)
        if match:
            episodes.append(tuple(map(int, match.groups())))
        match = ORIGIN.search(line)
        if match:
            if origin is not None:
                raise ValueError("multiple soak time origins")
            origin = int(match.group(1))
        match = EPISODE_COUNT.search(line)
        if match:
            if episode_count is not None:
                raise ValueError("multiple episode counts")
            episode_count = int(match.group(1))
        match = SUITE.search(line)
        if not match and re.search(r"lap=\d+ suite=\S+ phase=(?:start|end)\b", line):
            losses.append("malformed suite boundary: " + line.strip())
        if match:
            lap, name, phase, stamp = match.groups()
            key = (lap, name)
            if phase == "start":
                if key in starts:
                    losses.append(f"duplicate suite start: lap={lap} name={name}")
                    suites.append((starts[key], float("inf"), lap, name))
                starts[key] = int(stamp)
            elif key in starts:
                start = starts.pop(key)
                if int(stamp) < start:
                    raise ValueError(f"suite end precedes start: lap={lap} name={name}")
                suites.append((start, int(stamp), lap, name))
            else:
                losses.append(f"suite end without start: lap={lap} name={name}")
        match = RAW.search(line)
        if not match:
            if "tracelogger: buf " in line:
                losses.append("malformed trace record: " + line.strip())
            continue
        header, low, d1, d2 = (int(value, 0) for value in match.groups())
        if any(value < 0 or value >= WORD for value in (header, low, d1, d2)):
            raise ValueError("trace record word outside uint32 range")
        if ((header >> 24) & 0x3f) != 0:
            raise ValueError("non-CPU0 trace event: clock offsets are not anchored")
        cls, event = trace_class(header), trace_event(header)
        if cls == 1 and event == 1:
            next_reference = (d1 << 32) | d2
            if reference is not None and next_reference < reference:
                losses.append("control timestamps went backwards")
            if pending_max is not None and next_reference < pending_max:
                losses.append("trace event is after the next control; epoch or ordering "
                              "is ambiguous")
            reference = next_reference
            pending_max = None
            control_times.append(reference)
            if first_control is None:
                first_control = reference
        elif cls == 2 and event >= 128:
            if reference is None:
                raise ValueError("kcall event precedes the first control-time record")
            if d2 < threshold:
                raise ValueError("kcall duration below declared capture threshold")
            stamp = unwrap(low, reference)
            pending_max = max(pending_max, stamp) if pending_max is not None else stamp
            if stamp - reference >= WORD // 2:
                losses.append("trace event is at least half a wrap after its control; "
                              "epoch or ordering is ambiguous")
            # The CLOCK_MONOTONIC sample occurred somewhere in the bracket.
            end_lo = mono + cycles_to_ns(stamp - after, rate)
            end_hi = mono + cycles_to_ns(stamp - before, rate) + 1
            observed_ends.append((end_lo, end_hi))
            duration = (d2 * 1000000000 + rate - 1) // rate
            calls.append((end_lo - duration, end_hi, event - 128, d1, d2))
    if reference is None:
        raise ValueError("no control-time record in capture")
    if abs(first_control - before) > rate * 60:
        losses.append("first control time and clock anchor differ by over 60 seconds")
    if not period:
        raise ValueError("missing critical task period")
    if origin is None:
        raise ValueError("missing soak time origin")
    if any(periods < 1 for _, _, _, periods in episodes):
        raise ValueError("episode has zero periods")
    for t_ms, deadline, _, _ in episodes:
        delta = deadline - origin
        # C's signed division truncates towards zero, including pre-origin wakes.
        expected_ms = delta // 1000000 if delta >= 0 else -((-delta) // 1000000)
        if t_ms != expected_ms:
            losses.append("episode time does not match its deadline and soak origin")
    if episode_count is None or episode_count != len(episodes):
        losses.append(f"episode list incomplete or inconsistent: "
                      f"reported={episode_count} printed={len(episodes)}")
    for (lap, name), start in starts.items():
        losses.append(f"suite has no end: lap={lap} name={name}")
        suites.append((start, float("inf"), lap, name))
    if not suites:
        losses.append("no suite boundaries were recorded")
    if not passed:
        losses.append("tracelogger: PASS missing")
    if critical_end_index is None:
        losses.append("critical task end marker missing")
    elif trace_end_index is not None and trace_end_index < critical_end_index:
        losses.append("tracer ended before the critical task")
    if trace_stop is None:
        losses.append("trace stop timestamp missing")
    elif critical_end is not None and trace_stop < critical_end:
        losses.append("trace stopped before the critical task ended")
    if None not in (trace_end_index, trace_stop_index) and trace_end_index < trace_stop_index:
        losses.append("tracer PASS precedes its stop marker")
    # Observed trace timestamps can be sparse even during an active capture.
    # Check the first deadline against the capture markers separately; the
    # loose episode end below is an upper bound and cannot prove a late stop.
    for _, deadline, worst, _ in episodes:
        if deadline < mono or (trace_stop is not None and deadline > trace_stop):
            losses.append("episode deadline outside the marked capture window")
        if critical_end is not None and deadline + worst > critical_end:
            losses.append("episode wake is later than the critical task end")
    print("capture: event loss is only partly observable; completeness unknown")
    print(f"capture: calls below {threshold} ticks, handlers already running when "
          "tracing starts, and non-returning handlers are absent; "
          "duration and process identity are truncated to 32 and 16 bits respectively")
    print("clock: CPU0 only; anchor bracket=%d ticks; timestamps assume no lost "
          "control records and zero CPU0 trace offset" % (after - before))
    print("clock: delayed or lost records near a wrap can silently select the wrong "
          "epoch; correlate only with independent ordering evidence")
    print("kcall intervals are approximate: exit is stamped after the handler, "
          "and the unmeasured emit delay is not bounded")
    print("CPU0 kcall candidates may come from any process, including the observer "
          "and critical task; handler duration excludes subsequent peer wait")
    print("kcall and suite candidates overlap a loose episode bound, not necessarily "
          "the actual delayed wake; overlap does not establish causation")
    print("capture: candidate exclusion is unreliable; an unlisted call or missing "
          "overlap cannot exclude a kernel cause")
    control_lo = mono + cycles_to_ns(min(control_times) - after, rate)
    control_hi = mono + cycles_to_ns(max(control_times) - before, rate) + 1
    if observed_ends:
        control_lo = min(control_lo, *(lo for lo, _ in observed_ends))
        control_hi = max(control_hi, *(hi for _, hi in observed_ends))
    print(f"observed trace timestamps: {control_lo}..{control_hi} ns "
          "(not proof of complete capture)")
    for loss in losses:
        print("capture warning: " + loss)
    for index, (_, deadline, worst, periods) in enumerate(episodes, 1):
        end = deadline + (periods - 1) * period + worst
        print(f"episode {index}: first-wake upper bound={deadline}..{deadline + worst} ns "
              f"episode loose upper bound={deadline}..{end} ns periods={periods}")
        if deadline < control_lo or end > control_hi:
            print("  episode extends outside observed trace timestamps")
        found = False
        for start, finish, lap, name in suites:
            if start <= end and finish >= deadline:
                kind = "observer settle" if name.startswith("leak-after-") else "suite"
                print(f"  {kind} candidate: lap={lap} name={name}")
                found = True
        for start, finish, num, pidtid, ticks in calls:
            if start <= end and finish >= deadline:
                print(f"  kcall candidate: num={num} pidtid=0x{pidtid:x} "
                      f"ticks={ticks} interval={start}..{finish} ns")
                found = True
        if not found:
            print("  no observed candidate; this does not rule out a cause")
    if not episodes:
        print("no printed late episodes")
    return bool(losses)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log")
    args = parser.parse_args()
    try:
        return 1 if correlate(args.log) else 0
    except (OSError, ValueError) as exc:
        print(f"soak-trace-correlate: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
